/*
 * Misc cho QTI PAL theo cau truc 1VII.
 *
 * Blob 1VII giu o day toan bo policy khong thuoc module hieu ung nao:
 * - app whitelist (audio_app_white_list.xml) + invalid track restricted app list
 * - state effect/upmix/game/decoder do HP HAL day xuong
 * - mic preferred 1st/2nd/3rd + mapping custom key -> cau hinh mic
 * - check_write_skip (chan stream cua app bi han che)
 * - invalidate_out_track chay thread rieng (pthread detach + usleep)
 */

#define LOG_TAG "SonyMisc"

#include "SonyMiscExt.h"

#ifdef SONYMISC_EXT

#include <cutils/properties.h>
#include <cutils/str_parms.h>
#include <errno.h>
#include <log/log.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "PalDefs.h"
#include "Stream.h"

namespace {

constexpr const char *kWhitelistPath = "/vendor/etc/audio_app_white_list.xml";
constexpr const char *kInvalidTrackPath = "/vendor/etc/invalid_track_restricted_app_list.xml";

constexpr int kMicIndex1st = 1;
constexpr int kMicIndex2nd = 2;
constexpr int kMicIndex3rd = 3;

struct MiscStream {
    Stream *stream = nullptr;
    pal_stream_direction_t direction = PAL_AUDIO_OUTPUT;
    bool is_1st_mic_preferred = false;
    bool is_2nd_mic_preferred = false;
    bool is_3rd_mic_preferred = false;
    bool is_mic_used = false;
    int32_t preferred_index = 0;
};

std::mutex g_lock;
bool g_initialized = false;

/* App list */
std::vector<std::string> g_apps_preset;
std::vector<std::string> g_apps_user;
std::vector<std::string> g_apps_exclude;
std::vector<std::string> g_apps_invalid_track;
bool g_app_lists_loaded = false;

/* App dang phat */
std::string g_focused_app_name;
int32_t g_focused_app_uid = -1;
int32_t g_music_volume = 0;

/* Mic gan theo phan cung */
bool g_1st_mic_attached = true;
bool g_2nd_mic_attached = false;
bool g_3rd_mic_attached = false;
bool g_3rd_mic_capable_pf = false;
bool g_use_secondary_mic = false;

/* State effect */
int32_t g_effect_upmix_setting = 0;
int32_t g_restrict_upmix = 0;
int32_t g_effect_dsee_setting = 0;
int32_t g_effect_dolby_setting = 0;
int32_t g_enable_360ra = 0;
int32_t g_dolby_decoder = 0;
bool g_effect_enabled = false;
int32_t g_effect_mode = 0;
std::string g_custom_effect;

/* Cau hinh mic theo custom key */
struct MicConfig {
    bool audiorec_mic = false;
    bool unprocess_mic = false;
    bool camcorder_handset_mic = false;
    bool camcorder_speaker_mic = false;
    bool voicerec_mic = false;
    bool audiorec_headset_mic = false;
    bool camcorder_headset_mic = false;
    bool voip_tx = false;
    bool second_mic = false;
};
MicConfig g_mic_cfg;

/* Client check (SOMC) */
bool g_client_check_supported = false;
bool g_stop_client_check = false;

/* Invalidate sleep window (us) */
int32_t g_invalidate_sleep_before = 0;
int32_t g_invalidate_sleep_after = 0;
bool g_invalidate_skip = false;

std::vector<MiscStream *> g_streams;

/* ---------- helper ---------- */

std::vector<std::string> parse_xml_packages(const char *path) {
    std::vector<std::string> out;
    FILE *fp = fopen(path, "r");
    if (!fp) {
        ALOGW("%s: khong mo duoc %s: %d", __func__, path, errno);
        return out;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return out;
    }
    long sz = ftell(fp);
    if (sz <= 0 || sz > 1024 * 1024 || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return out;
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
        if (!pkg.empty()) out.push_back(pkg);
        pos = end + close_tag.size();
    }
    return out;
}

void parse_csv(const char *csv, std::vector<std::string> &out) {
    out.clear();
    if (!csv || !csv[0]) return;
    std::string copy(csv);
    char *saveptr = nullptr;
    for (char *tok = strtok_r(&copy[0], ",", &saveptr); tok != nullptr;
         tok = strtok_r(nullptr, ",", &saveptr)) {
        if (tok[0]) out.emplace_back(tok);
    }
}

std::string join_csv(const std::vector<std::string> &list) {
    std::string csv;
    for (size_t i = 0; i < list.size(); ++i) {
        if (i) csv += ",";
        csv += list[i];
    }
    return csv;
}

bool match_prefix(const std::string &name, const std::vector<std::string> &list) {
    if (name.empty()) return false;
    for (const auto &prefix : list) {
        if (!prefix.empty() && name.compare(0, prefix.size(), prefix) == 0) return true;
    }
    return false;
}

void load_app_lists_locked() {
    if (g_app_lists_loaded) return;
    g_app_lists_loaded = true;
    g_apps_preset = parse_xml_packages(kWhitelistPath);
    g_apps_invalid_track = parse_xml_packages(kInvalidTrackPath);
    ALOGI("%s: whitelist=%zu invalid_track=%zu", __func__,
          g_apps_preset.size(), g_apps_invalid_track.size());
}

MiscStream *find_stream_locked(Stream *s) {
    for (MiscStream *ms : g_streams) {
        if (ms->stream == s) return ms;
    }
    return nullptr;
}

/* ---------- invalidate_out_track thread ---------- */

struct InvalidateRequest {
    Stream *stream;
    int32_t request_id;
};

void *invalidate_out_track_thread(void *arg) {
    auto *req = static_cast<InvalidateRequest *>(arg);
    if (!req) return nullptr;

    if (g_invalidate_sleep_before > 0) {
        usleep(static_cast<useconds_t>(g_invalidate_sleep_before) * 1000);
    }
    if (req->stream) {
        /* Bao HAL biet track output da bi invalidate: day lenh flush xuong session */
        ALOGI("misc: invalidate_out_track request=%d stream=%p", req->request_id,
              req->stream);
        req->stream->flush();
    }
    if (g_invalidate_sleep_after > 0) {
        usleep(static_cast<useconds_t>(g_invalidate_sleep_after) * 1000);
    }
    delete req;
    return nullptr;
}

void start_invalidate_thread_locked(Stream *s, int32_t request_id) {
    if (g_invalidate_skip) {
        ALOGI("misc: vendor.audio.invalidate_skip=1, bo qua invalidate_out_track");
        return;
    }
    auto *req = new InvalidateRequest();
    req->stream = s;
    req->request_id = request_id;

    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int ret = pthread_create(&th, &attr, invalidate_out_track_thread, req);
    pthread_attr_destroy(&attr);
    if (ret != 0) {
        ALOGE("misc: tao thread invalidate_out_track loi %d", ret);
        delete req;
    }
}

}  // namespace

void sony_misc_init(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (g_initialized) return;
    g_initialized = true;

    load_app_lists_locked();

    g_1st_mic_attached = property_get_bool("vendor.audio.1st_mic_attached", true);
    g_2nd_mic_attached = property_get_bool("vendor.audio.2nd_mic_attached", false);
    g_3rd_mic_attached = property_get_bool("vendor.audio.3rd_mic_attached", false);
    g_3rd_mic_capable_pf = property_get_bool("vendor.audio.3rd_mic_capable_pf", false);
    g_invalidate_sleep_before =
            property_get_int32("vendor.audio.invalidate_sleep_before", 0);
    g_invalidate_sleep_after =
            property_get_int32("vendor.audio.invalidate_sleep_after", 0);

    int ui_version = property_get_int32("ro.vendor.audio.setting_ui_version", 0);
    ALOGI("%s: initialized (mic 1st=%d 2nd=%d 3rd=%d ui=%d)", __func__,
          g_1st_mic_attached ? 1 : 0, g_2nd_mic_attached ? 1 : 0,
          g_3rd_mic_attached ? 1 : 0, ui_version);
}

void sony_misc_deinit(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    for (MiscStream *ms : g_streams) delete ms;
    g_streams.clear();
    g_apps_preset.clear();
    g_apps_user.clear();
    g_apps_exclude.clear();
    g_apps_invalid_track.clear();
    g_app_lists_loaded = false;
    g_initialized = false;
    ALOGI("%s: deinit", __func__);
}

void sony_misc_dump(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    ALOGI("----------------");
    ALOGI("music_volume: %d", g_music_volume);
    ALOGI("focused_app_uid: %d", g_focused_app_uid);
    ALOGI("focused_app_name: %s", g_focused_app_name.c_str());
    ALOGI("is_2nd_mic_enabled: %d", g_mic_cfg.second_mic ? 1 : 0);
    ALOGI("is_1st_mic_attached: %d", g_1st_mic_attached ? 1 : 0);
    ALOGI("is_2nd_mic_attached: %d", g_2nd_mic_attached ? 1 : 0);
    ALOGI("is_3rd_mic_attached: %d", g_3rd_mic_attached ? 1 : 0);
    ALOGI("effect_upmix_setting: %d", g_effect_upmix_setting);
    ALOGI("restrict_upmix: %d", g_restrict_upmix);
    ALOGI("effect_dsee_setting: %d", g_effect_dsee_setting);
    ALOGI("effect_dolby_setting: %d", g_effect_dolby_setting);
    ALOGI("enable_360ra: %d", g_enable_360ra);
    ALOGI("dolby_decoder: %d", g_dolby_decoder);
    ALOGI("effect_enable: %d", g_effect_enabled ? 1 : 0);
    ALOGI("effect_mode: %d", g_effect_mode);
    ALOGI("custom_effect: %s", g_custom_effect.c_str());
    ALOGI("apps_preset: %s", join_csv(g_apps_preset).c_str());
    ALOGI("apps_exclude: %s", join_csv(g_apps_exclude).c_str());
    ALOGI("apps_user: %s", join_csv(g_apps_user).c_str());

    int i = 0;
    for (MiscStream *ms : g_streams) {
        struct pal_stream_attributes a = {};
        if (ms->stream) ms->stream->getStreamAttributes(&a);
        if (ms->direction == PAL_AUDIO_INPUT) {
            ALOGI("i_stream[%d] is_1st_mic_preferred: %d", i,
                  ms->is_1st_mic_preferred ? 1 : 0);
            ALOGI("i_stream[%d] is_2nd_mic_preferred: %d", i,
                  ms->is_2nd_mic_preferred ? 1 : 0);
            ALOGI("i_stream[%d] is_3rd_mic_preferred: %d", i,
                  ms->is_3rd_mic_preferred ? 1 : 0);
            ALOGI("i_stream[%d] is_mic_used: %d", i, ms->is_mic_used ? 1 : 0);
            ALOGI("i_stream[%d] use_case: %d", i, a.type);
            ALOGI("i_stream[%d] sample_rate: %u", i, a.in_media_config.sample_rate);
            ALOGI("i_stream[%d] bit_width: %u", i, a.in_media_config.bit_width);
            ALOGI("i_stream[%d] channels: %u", i,
                  a.in_media_config.ch_info.channels);
        } else {
            ALOGI("o_stream[%d] client_app_uid: %d", i, g_focused_app_uid);
            ALOGI("o_stream[%d] use_case: %d", i, a.type);
            ALOGI("o_stream[%d] sample_rate: %u", i, a.out_media_config.sample_rate);
            ALOGI("o_stream[%d] bit_width: %u", i, a.out_media_config.bit_width);
            ALOGI("o_stream[%d] channels: %u", i,
                  a.out_media_config.ch_info.channels);
            ALOGI("o_stream[%d] client_app_name: %s", i, g_focused_app_name.c_str());
        }
        ++i;
    }
}

void sony_misc_stream_open(Stream *s, pal_stream_direction_t dir) {
    if (!s) return;
    std::lock_guard<std::mutex> lock(g_lock);
    if (find_stream_locked(s)) return;
    auto *ms = new MiscStream();
    ms->stream = s;
    ms->direction = dir;
    g_streams.push_back(ms);
}

void sony_misc_stream_close(Stream *s) {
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

int sony_misc_check_write_skip(Stream *s) {
    if (!s) return 0;
    std::lock_guard<std::mutex> lock(g_lock);
    if (g_focused_app_name.empty()) return 0;
    load_app_lists_locked();
    if (match_prefix(g_focused_app_name, g_apps_invalid_track)) {
        ALOGW("%s: chan ghi cho app %s (invalid track list)", __func__,
              g_focused_app_name.c_str());
        return 1;
    }
    return 0;
}

int sony_misc_mic_preferred(Stream *s, int mic_index) {
    if (!s) return -EINVAL;
    std::lock_guard<std::mutex> lock(g_lock);
    MiscStream *ms = find_stream_locked(s);
    if (!ms) return -ENOENT;
    switch (mic_index) {
        case kMicIndex1st:
            ms->is_1st_mic_preferred = true;
            ms->is_2nd_mic_preferred = false;
            ms->is_3rd_mic_preferred = false;
            ms->is_mic_used = true;
            ms->preferred_index = kMicIndex1st;
            ALOGI("%s: is_1st mic is preferred", __func__);
            break;
        case kMicIndex2nd:
            ms->is_1st_mic_preferred = false;
            ms->is_2nd_mic_preferred = true;
            ms->is_3rd_mic_preferred = false;
            ms->is_mic_used = true;
            ms->preferred_index = kMicIndex2nd;
            ALOGI("%s: is_2nd mic is preferred", __func__);
            break;
        case kMicIndex3rd:
            ms->is_1st_mic_preferred = false;
            ms->is_2nd_mic_preferred = false;
            ms->is_3rd_mic_preferred = true;
            ms->is_mic_used = true;
            ms->preferred_index = kMicIndex3rd;
            ALOGI("%s: is_3rd mic is preferred", __func__);
            break;
        default:
            return -EINVAL;
    }
    return 0;
}

int sony_misc_stream_i_mic_change_needed(Stream *s) {
    if (!s) return 0;
    std::lock_guard<std::mutex> lock(g_lock);
    MiscStream *ms = find_stream_locked(s);
    if (!ms || ms->direction != PAL_AUDIO_INPUT) return 0;
    /* Can doi mic khi mic dang preferred khong con gan voi phan cung */
    if (ms->is_2nd_mic_preferred && !g_2nd_mic_attached) return 1;
    if (ms->is_3rd_mic_preferred && !g_3rd_mic_attached) return 1;
    if (ms->is_1st_mic_preferred && !g_1st_mic_attached) {
        /* Khong con mic nao: bao khong doi duoc */
        return 0;
    }
    return 0;
}

/* Ban noi bo: caller da giu g_lock, khong lock lai (std::mutex khong tai nhap) */
static int update_custom_config_locked(const char *custom_key, const char *custom_value) {
    if (!custom_key) return -EINVAL;
    std::string key(custom_key);
    std::string val = custom_value ? custom_value : "";

    /* address=bottom/top/back: chon mic vat ly */
    if (key == "address") {
        if (val == "bottom") {
            ALOGI("%s: address=bottom (handset mic)", __func__);
        } else if (val == "top") {
            ALOGI("%s: address=top (2nd mic)", __func__);
        } else if (val == "back") {
            ALOGI("%s: address=back (3rd mic)", __func__);
        }
        return 0;
    }

    /* Cac custom key cua Sony: bat/tat cau hinh mic theo use case */
    if (key == "sony-handset-mic-2nd-mono") {
        g_mic_cfg.second_mic = true;
    } else if (key == "sony-handset-mic-audiorec-mono" ||
               key == "sony-handset-mic-audiorec-mono-2" ||
               key == "sony-handset-mic-audiorec-stereo") {
        g_mic_cfg.audiorec_mic = true;
    } else if (key == "sony-handset-mic-unprocess-mono" ||
               key == "sony-handset-mic-unprocess-mono-2" ||
               key == "sony-handset-mic-unprocess-stereo") {
        g_mic_cfg.unprocess_mic = true;
    } else if (key == "sony-handset-mic-camcorder-mono" ||
               key == "sony-handset-mic-camcorder-mono-2" ||
               key == "sony-handset-mic-camcorder-stereo") {
        g_mic_cfg.camcorder_handset_mic = true;
    } else if (key == "sony-speaker-mic-camcorder-mono" ||
               key == "sony-speaker-mic-camcorder-stereo") {
        g_mic_cfg.camcorder_speaker_mic = true;
    } else if (key == "sony-handset-mic-voicerec-mono" ||
               key == "sony-handset-mic-voicerec-mono-2" ||
               key == "sony-handset-mic-voicerec-stereo") {
        g_mic_cfg.voicerec_mic = true;
    } else if (key == "sony-headset-mic-audiorec-mono") {
        g_mic_cfg.audiorec_headset_mic = true;
    } else if (key == "sony-headset-mic-camcorder-mono") {
        g_mic_cfg.camcorder_headset_mic = true;
    } else if (key == "nn-sm") {
        g_mic_cfg.voip_tx = true;
    } else if (key == "dual-mic") {
        g_mic_cfg.second_mic = true;
    } else {
        ALOGV("%s: custom key khong quan ly: %s", __func__, custom_key);
    }
    return 0;
}

int sony_misc_update_custom_config(const char *custom_key, const char *custom_value) {
    std::lock_guard<std::mutex> lock(g_lock);
    return update_custom_config_locked(custom_key, custom_value);
}

int sony_misc_set_param(void *p) {
    if (!p) return 0;
    auto *parms = static_cast<struct str_parms *>(p);
    std::lock_guard<std::mutex> lock(g_lock);

    char buf[5120] = {};
    int len = 0;
    int val = 0;

    len = str_parms_get_str(parms, "package_name", buf, sizeof(buf));
    if (len > 0 && len < static_cast<int>(sizeof(buf))) {
        g_focused_app_name = buf;
    }

    if (str_parms_get_int(parms, "package_uid", &val) >= 0) {
        g_focused_app_uid = val;
    }

    if (str_parms_get_int(parms, "stream_music_volume", &val) >= 0) {
        g_music_volume = val;
    }

    /* Whitelist do app SE day xuong, luu lai de tra loi get */
    len = str_parms_get_str(parms, "audio_playback_effect_supported_apps_preset",
                            buf, sizeof(buf));
    if (len > 0 && len < static_cast<int>(sizeof(buf))) {
        parse_csv(buf, g_apps_preset);
        ALOGI("%s: apps_preset=%zu", __func__, g_apps_preset.size());
    }
    len = str_parms_get_str(parms, "audio_playback_effect_supported_apps_user_registed",
                            buf, sizeof(buf));
    if (len > 0 && len < static_cast<int>(sizeof(buf))) {
        parse_csv(buf, g_apps_user);
        ALOGI("%s: apps_user=%zu", __func__, g_apps_user.size());
    }
    len = str_parms_get_str(parms, "audio_playback_effect_supported_apps_exclude_preset",
                            buf, sizeof(buf));
    if (len > 0 && len < static_cast<int>(sizeof(buf))) {
        parse_csv(buf, g_apps_exclude);
        ALOGI("%s: apps_exclude=%zu", __func__, g_apps_exclude.size());
    }

    if (str_parms_get_int(parms, "audio_playback_effect_hal_restart_sign", &val) >= 0) {
        ALOGI("%s: hal_restart_sign=%d", __func__, val);
        /* Restart HAL: bo state app list de nap lai tu file khi can */
        g_app_lists_loaded = false;
    }

    if (str_parms_get_int(parms, "360ra_upmix_headphone", &val) >= 0) {
        g_effect_upmix_setting = val;
    }
    if (str_parms_get_int(parms, "somc-restrict-upmix", &val) >= 0) {
        g_restrict_upmix = val;
    }
    if (str_parms_get_int(parms, "dsee_hx_state", &val) >= 0) {
        g_effect_dsee_setting = val;
    }
    if (str_parms_get_int(parms, "dle_ds_state", &val) >= 0) {
        g_effect_dolby_setting = val;
    }
    /* somc_eq_enable do SonyDolbyExt quan ly; khong giu ban sao thu hai o day */
    if (str_parms_get_int(parms, "dl_dec_type", &val) >= 0) {
        g_dolby_decoder = val;
    }
    if (str_parms_get_int(parms, "360ra_contents", &val) >= 0) {
        g_enable_360ra = val;
    }
    if (str_parms_get_int(parms, "use_secondary_mic", &val) >= 0) {
        g_use_secondary_mic = (val != 0);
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
    if (str_parms_get_int(parms, "somc_start_client_check", &val) >= 0) {
        g_client_check_supported = true;
        g_stop_client_check = false;
        ALOGI("%s: somc_start_client_check", __func__);
    }
    if (str_parms_get_int(parms, "somc_invalidate_track", &val) >= 0) {
        Stream *target = nullptr;
        {
            for (MiscStream *ms : g_streams) {
                if (ms->direction == PAL_AUDIO_OUTPUT) {
                    target = ms->stream;
                    break;
                }
            }
        }
        start_invalidate_thread_locked(target, val);
    }
    if (str_parms_get_int(parms, "request_invalidate_out_track", &val) >= 0) {
        Stream *target = nullptr;
        for (MiscStream *ms : g_streams) {
            if (ms->direction == PAL_AUDIO_OUTPUT) {
                target = ms->stream;
                break;
            }
        }
        start_invalidate_thread_locked(target, val);
    }
    if (str_parms_get_int(parms, "vendor.audio.invalidate_skip", &val) >= 0) {
        g_invalidate_skip = (val != 0);
    }

    /* Custom config tu HAL: address / sony-* key */
    len = str_parms_get_str(parms, "custom_key", buf, sizeof(buf));
    if (len > 0 && len < static_cast<int>(sizeof(buf))) {
        char value[512] = {};
        int vlen = str_parms_get_str(parms, "custom_value", value, sizeof(value));
        /* dang giu g_lock; goi ban noi bo de khong lock lai */
        update_custom_config_locked(buf, vlen > 0 ? value : "");
    }

    return 0;
}

int sony_misc_get_param(void *q, void *r) {
    if (!q || !r) return 0;
    auto *query = static_cast<struct str_parms *>(q);
    auto *reply = static_cast<struct str_parms *>(r);
    std::lock_guard<std::mutex> lock(g_lock);

    char val[5120] = {};
    load_app_lists_locked();

    if (str_parms_get_str(query, "audio_playback_effect_hal_restart_sign", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "audio_playback_effect_hal_restart_sign", 0);
    }
    if (str_parms_get_str(query, "audio_playback_effect_supported_apps_preset", val, sizeof(val)) >= 0) {
        str_parms_add_str(reply, "audio_playback_effect_supported_apps_preset",
                          join_csv(g_apps_preset).c_str());
    }
    if (str_parms_get_str(query, "audio_playback_effect_supported_apps_user_registed", val, sizeof(val)) >= 0) {
        str_parms_add_str(reply, "audio_playback_effect_supported_apps_user_registed",
                          join_csv(g_apps_user).c_str());
    }
    if (str_parms_get_str(query, "audio_playback_effect_supported_apps_exclude_preset", val, sizeof(val)) >= 0) {
        str_parms_add_str(reply, "audio_playback_effect_supported_apps_exclude_preset",
                          join_csv(g_apps_exclude).c_str());
    }
    if (str_parms_get_str(query, "somc_is_client_check_supported", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "somc_is_client_check_supported",
                          g_client_check_supported ? 1 : 0);
    }
    if (str_parms_get_str(query, "somc_stop_client_check", val, sizeof(val)) >= 0) {
        g_stop_client_check = true;
        str_parms_add_int(reply, "somc_stop_client_check", 1);
    }
    if (str_parms_get_str(query, "3rd_mic_capable_pf", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "3rd_mic_capable_pf", g_3rd_mic_capable_pf ? 1 : 0);
    }
    if (str_parms_get_str(query, "1st_mic_attached", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "1st_mic_attached", g_1st_mic_attached ? 1 : 0);
    }
    if (str_parms_get_str(query, "2nd_mic_attached", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "2nd_mic_attached", g_2nd_mic_attached ? 1 : 0);
    }
    if (str_parms_get_str(query, "3rd_mic_attached", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "3rd_mic_attached", g_3rd_mic_attached ? 1 : 0);
    }
    if (str_parms_get_str(query, "use_secondary_mic", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "use_secondary_mic", g_use_secondary_mic ? 1 : 0);
    }
    if (str_parms_get_str(query, "somc-restrict-upmix", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "somc-restrict-upmix", g_restrict_upmix);
    }
    if (str_parms_get_str(query, "somc-audioeffect-enable", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "somc-audioeffect-enable", g_effect_enabled ? 1 : 0);
    }
    return 0;
}

/* ---------- getter policy ---------- */

int sony_misc_audiorec_mic_enabled(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_mic_cfg.audiorec_mic ? 1 : 0;
}
int sony_misc_unprocess_mic_enabled(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_mic_cfg.unprocess_mic ? 1 : 0;
}
int sony_misc_camcorder_handset_mic_enabled(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_mic_cfg.camcorder_handset_mic ? 1 : 0;
}
int sony_misc_camcorder_speaker_mic_enabled(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_mic_cfg.camcorder_speaker_mic ? 1 : 0;
}
int sony_misc_voicerec_mic_enabled(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_mic_cfg.voicerec_mic ? 1 : 0;
}
int sony_misc_audiorec_headset_mic_enabled(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_mic_cfg.audiorec_headset_mic ? 1 : 0;
}
int sony_misc_camcorder_headset_mic_enabled(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_mic_cfg.camcorder_headset_mic ? 1 : 0;
}
int sony_misc_voip_tx_enabled(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_mic_cfg.voip_tx ? 1 : 0;
}
int sony_misc_2nd_mic_enabled(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_mic_cfg.second_mic ? 1 : 0;
}
int sony_misc_effect_upmix_setting(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_effect_upmix_setting;
}
int sony_misc_restrict_upmix(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_restrict_upmix;
}
int sony_misc_effect_dsee_setting(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_effect_dsee_setting;
}
int sony_misc_effect_dolby_setting(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_effect_dolby_setting;
}
int sony_misc_enable_360ra(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_enable_360ra;
}
int sony_misc_dolby_decoder(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_dolby_decoder;
}

#endif /* SONYMISC_EXT */
