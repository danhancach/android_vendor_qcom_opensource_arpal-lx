/*
 * Trang thai DSEE Ultimate va danh sach app uu tien cho QTI PAL (theo kien truc 1VII:
 * PAL chi giu state cho policy/UI, khong xu ly DSP trong duong ghi PCM).
 */

#define LOG_TAG "SonyDSEE"

#include "SonyDseeExt.h"
#include "SonyWindNrExt.h"

#ifdef SONYDSEE_EXT

#include <cutils/properties.h>
#include <cutils/str_parms.h>
#include <errno.h>
#include <log/log.h>
#include <mutex>
#include <stdio.h>
#include <string>
#include <string.h>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Stream.h"

namespace {

constexpr const char *kXmlWhitelistPath = "/vendor/etc/audio_app_white_list.xml";
constexpr const char *kParamFileFmt = "/data/vendor/audio/dsee_params_%u";
constexpr const char *kParamFallbackFmt = "/data/vendor/misc/audio/dsee_params_%u";
constexpr const char *kAppListFile = "/data/vendor/audio/sony_effect_apps.conf";
constexpr const char *kAppListFallback = "/data/vendor/misc/audio/sony_effect_apps.conf";

struct CodecClientInfo {
    uint32_t codec_format = 1;
    int32_t avg_bitrate = -1;
};

struct DseeStream {
    Stream *stream = nullptr;
    pal_stream_callback cb = nullptr;
    uint64_t cookie = 0;
    int32_t active = 0;
    int32_t format = 0;
    int32_t bitrate = 0;
};

std::mutex g_lock;
bool g_initialized = false;
/* Trang thai 360 Upmix headphone: 0 = tat, 1..3 = profile (music/cinema/auto) */
int g_upmix_headphone = 0;
bool g_enabled = false;
int32_t g_dsee_active = 0;
int32_t g_dsee_format = 0;
int32_t g_dsee_bitrate = 0;
int32_t g_upscale_rate = 192000;
uint32_t g_user_id = 0;
int32_t g_playing_uid = -1;
std::string g_playing_name;
std::vector<std::string> g_pri_apps;
std::vector<std::string> g_exc_apps;
std::vector<std::string> g_xml_apps;
/* Danh sach tuy bien tu SoundEnhancement (Effect Priority UI), luu ben qua reboot */
std::vector<std::string> g_exclude_apps;   // audio_playback_effect_supported_apps_exclude_preset
std::vector<std::string> g_user_apps;      // audio_playback_effect_supported_apps_user_registed
bool g_app_lists_loaded = false;
std::unordered_map<int32_t, CodecClientInfo> g_codec_clients;
std::vector<DseeStream *> g_streams;

bool read_dsee_param_file(uint32_t user_id) {
    g_upscale_rate = 192000;
    char path[128];
    const char *fmts[2] = {kParamFileFmt, kParamFallbackFmt};
    for (const char *fmt : fmts) {
        snprintf(path, sizeof(path), fmt, user_id);
        FILE *fp = fopen(path, "r");
        if (!fp) continue;
        int val = 0;
        int matched = fscanf(fp, "dsee_hx_state:%d", &val);
        int rate = 0;
        if (matched == 1 && fscanf(fp, " dsee_upscale_rate:%d", &rate) == 1 &&
            (rate == 96000 || rate == 192000)) {
            g_upscale_rate = rate;
        }
        fclose(fp);
        if (matched == 1) {
            ALOGI("%s: loaded %s -> state=%d rate=%d", __func__, path, val != 0,
                  g_upscale_rate);
            return val != 0;
        }
    }
    return false;
}

void save_dsee_param_file(uint32_t user_id) {
    char path[128];
    snprintf(path, sizeof(path), kParamFileFmt, user_id);
    FILE *fp = fopen(path, "w");
    if (!fp) {
        snprintf(path, sizeof(path), kParamFallbackFmt, user_id);
        fp = fopen(path, "w");
    }
    if (!fp) {
        ALOGW("%s: khong ghi duoc file user %u: %d", __func__, user_id, errno);
        return;
    }
    fprintf(fp, "dsee_hx_state:%d\n", g_enabled ? 1 : 0);
    fprintf(fp, "dsee_upscale_rate:%d\n", g_upscale_rate);
    fclose(fp);
}

void remove_dsee_param_file(uint32_t user_id) {
    char path[128];
    snprintf(path, sizeof(path), kParamFileFmt, user_id);
    if (remove(path) != 0 && errno != ENOENT) {
        ALOGW("%s: xoa %s loi: %d", __func__, path, errno);
    }
}

void load_xml_whitelist() {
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
        if (!pkg.empty()) {
            g_xml_apps.push_back(pkg);
        }
        pos = end + close_tag.size();
    }
    ALOGI("%s: loaded %zu whitelist entries", __func__, g_xml_apps.size());
}

void parse_csv_apps(const char *csv, std::vector<std::string> &out) {
    out.clear();
    if (!csv || !csv[0]) return;
    std::string copy(csv);
    char *saveptr = nullptr;
    for (char *tok = strtok_r(&copy[0], ",", &saveptr); tok != nullptr;
         tok = strtok_r(nullptr, ",", &saveptr)) {
        if (tok[0]) out.emplace_back(tok);
    }
}

std::string join_csv_apps(const std::vector<std::string> &list) {
    std::string csv;
    for (size_t i = 0; i < list.size(); ++i) {
        if (i > 0) csv += ",";
        csv += list[i];
    }
    return csv;
}

/* Dinh dang file: 2 dong "exclude=a,b,c" va "user=x,y" */
void load_app_lists_locked() {
    if (g_app_lists_loaded) return;
    g_app_lists_loaded = true;
    for (const char *path : {kAppListFile, kAppListFallback}) {
        FILE *fp = fopen(path, "r");
        if (!fp) continue;
        char line[8192];
        while (fgets(line, sizeof(line), fp)) {
            char *nl = strchr(line, '\n');
            if (nl) *nl = '\0';
            if (!strncmp(line, "exclude=", 8)) {
                parse_csv_apps(line + 8, g_exclude_apps);
            } else if (!strncmp(line, "user=", 5)) {
                parse_csv_apps(line + 5, g_user_apps);
            }
        }
        fclose(fp);
        ALOGI("%s: loaded exclude=%zu user=%zu", __func__,
              g_exclude_apps.size(), g_user_apps.size());
        return;
    }
}

void save_app_lists_locked() {
    char path[128];
    snprintf(path, sizeof(path), "%s", kAppListFile);
    FILE *fp = fopen(path, "w");
    if (!fp) {
        snprintf(path, sizeof(path), "%s", kAppListFallback);
        fp = fopen(path, "w");
    }
    if (!fp) {
        ALOGW("%s: khong ghi duoc %s (%d)", __func__, path, errno);
        return;
    }
    fprintf(fp, "exclude=%s\nuser=%s\n",
            join_csv_apps(g_exclude_apps).c_str(),
            join_csv_apps(g_user_apps).c_str());
    fclose(fp);
}

void apply_persisted_list_param(struct str_parms *parms, const char *key,
                                std::vector<std::string> &target, char *buf, size_t buf_sz) {
    int len = str_parms_get_str(parms, key, buf, buf_sz);
    if (len < 0 || len >= static_cast<int>(buf_sz)) return;
    load_app_lists_locked();
    std::vector<std::string> next;
    parse_csv_apps(buf, next);
    if (next != target) {
        target = std::move(next);
        save_app_lists_locked();
    }
    ALOGI("%s: %s=%zu", __func__, key, target.size());
}

bool match_app_prefix(const std::string &name, const std::vector<std::string> &list) {
    if (name.empty()) return false;
    for (const auto &prefix : list) {
        if (!prefix.empty() && name.compare(0, prefix.size(), prefix) == 0) {
            return true;
        }
    }
    return false;
}

bool is_prioritized_app_locked() {
    if (property_get_bool("vendor.dsee.prioritized_for_debug", false)) {
        return true;
    }
    load_app_lists_locked();
    if (match_app_prefix(g_playing_name, g_exc_apps)) {
        return false;
    }
    if (match_app_prefix(g_playing_name, g_exclude_apps)) {
        return false;
    }
    return match_app_prefix(g_playing_name, g_pri_apps) ||
           match_app_prefix(g_playing_name, g_xml_apps) ||
           match_app_prefix(g_playing_name, g_user_apps);
}

DseeStream *find_stream_locked(Stream *s) {
    for (DseeStream *ds : g_streams) {
        if (ds->stream == s) return ds;
    }
    return nullptr;
}

}  // namespace

void sony_dsee_init() {
    std::lock_guard<std::mutex> lock(g_lock);
    if (g_initialized) return;
    g_user_id = 0;
    g_enabled = read_dsee_param_file(g_user_id);
    load_xml_whitelist();
    g_initialized = true;
    ALOGI("%s: initialized (state=%d)", __func__, g_enabled ? 1 : 0);
}

void sony_dsee_deinit() {
    std::lock_guard<std::mutex> lock(g_lock);
    for (DseeStream *ds : g_streams) {
        delete ds;
    }
    g_streams.clear();
    g_pri_apps.clear();
    g_exc_apps.clear();
    g_xml_apps.clear();
    g_codec_clients.clear();
    g_initialized = false;
}

int sony_dsee_set_param(void *p) {
    if (!p) return 0;
    auto *parms = static_cast<struct str_parms *>(p);
    std::lock_guard<std::mutex> lock(g_lock);

    int val = 0;
    if (str_parms_get_int(parms, "user_switched", &val) >= 0 && val >= 0) {
        g_user_id = static_cast<uint32_t>(val);
        g_enabled = read_dsee_param_file(g_user_id);
    }
    if (str_parms_get_int(parms, "user_removed", &val) >= 0 && val >= 0) {
        remove_dsee_param_file(static_cast<uint32_t>(val));
    }
    if (str_parms_get_int(parms, "dsee_hx_state", &val) >= 0) {
        if (val >= 0 && val < 2) {
            bool next_state = (val != 0);
            if (next_state != g_enabled) {
                g_enabled = next_state;
                save_dsee_param_file(g_user_id);
                ALOGI("%s: update dsee_data->dsee_hx_state to %d", __func__,
                      g_enabled ? 1 : 0);
            }
        } else {
            ALOGE("%s: dsee_hx_state invalid state %d", __func__, val);
        }
    }
    if (str_parms_get_int(parms, "dsee_hx_active", &val) >= 0) {
        g_dsee_active = val;
        for (DseeStream *ds : g_streams) ds->active = val;
    }
    if (str_parms_get_int(parms, "dsee_hx_format", &val) >= 0) {
        g_dsee_format = val;
        for (DseeStream *ds : g_streams) ds->format = val;
    }
    if (str_parms_get_int(parms, "dsee_hx_bitrate", &val) >= 0) {
        g_dsee_bitrate = val;
        for (DseeStream *ds : g_streams) ds->bitrate = val;
    }
    if (str_parms_get_int(parms, "dsee_upscale_rate", &val) >= 0) {
        if (val == 96000 || val == 192000) {
            if (g_upscale_rate != val) {
                g_upscale_rate = val;
                save_dsee_param_file(g_user_id);
                ALOGI("%s: dsee_upscale_rate=%d", __func__, g_upscale_rate);
            }
        } else {
            ALOGE("%s: dsee_upscale_rate invalid %d", __func__, val);
        }
    }
    if (str_parms_get_int(parms, "playing_pkg_uid", &val) >= 0) {
        g_playing_uid = val;
    }
    if (str_parms_get_int(parms, "360ra_upmix_headphone", &val) >= 0) {
        if (val >= 0 && val <= 3) {
            g_upmix_headphone = val;
        }
    }

    char buf[5120] = {};
    int len = str_parms_get_str(parms, "playing_pkg_name", buf, sizeof(buf));
    if (len >= 0 && len < static_cast<int>(sizeof(buf))) {
        g_playing_name = buf;
    }
    len = str_parms_get_str(parms, "somc-prioritized-apps", buf, sizeof(buf));
    if (len >= 0 && len < static_cast<int>(sizeof(buf))) {
        parse_csv_apps(buf, g_pri_apps);
    }
    len = str_parms_get_str(parms, "somc-excluded-apps", buf, sizeof(buf));
    if (len >= 0 && len < static_cast<int>(sizeof(buf))) {
        parse_csv_apps(buf, g_exc_apps);
    }
    apply_persisted_list_param(parms, "audio_playback_effect_supported_apps_exclude_preset",
                               g_exclude_apps, buf, sizeof(buf));
    apply_persisted_list_param(parms, "audio_playback_effect_supported_apps_user_registed",
                               g_user_apps, buf, sizeof(buf));
    len = str_parms_get_str(parms, "chk_upmix_playing_pkg_name", buf, sizeof(buf));
    if (len > 0 && len < static_cast<int>(sizeof(buf))) {
        /* Nguon ten package du phong khi chi co uid */
        g_playing_name = buf;
    }

    int uid = 0;
    if (str_parms_get_int(parms, "codec_client_uid", &uid) >= 0) {
        int cstate = 0;
        if (str_parms_get_int(parms, "codec_client_state", &cstate) >= 0) {
            if (cstate == 0) {
                g_codec_clients.erase(uid);
            } else {
                int bitrate = -1;
                int cfmt = 1;
                if (str_parms_get_int(parms, "codec_bitrate", &bitrate) >= 0 &&
                    str_parms_get_int(parms, "codec_format", &cfmt) >= 0) {
                    g_codec_clients[uid] = {
                        static_cast<uint32_t>(cfmt), bitrate};
                }
            }
        }
    }
    sony_wind_nr_set_param(p);
    return 0;
}

int sony_dsee_get_param(void *q, void *r) {
    if (!q || !r) return 0;
    auto *query = static_cast<struct str_parms *>(q);
    auto *reply = static_cast<struct str_parms *>(r);
    std::lock_guard<std::mutex> lock(g_lock);

    DseeStream *first = g_streams.empty() ? nullptr : g_streams.front();
    int32_t active = first ? first->active : g_dsee_active;
    int32_t fmt = first ? first->format : g_dsee_format;
    int32_t br = first ? first->bitrate : g_dsee_bitrate;

    char val[256] = {};
    if (str_parms_get_str(query, "dsee_ultimate_supported", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "dsee_ultimate_supported", 1);
    }
    if (str_parms_get_str(query, "dsee_hx_state", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "dsee_hx_state", g_enabled ? 1 : 0);
    }
    if (str_parms_get_str(query, "dsee_hx_active", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "dsee_hx_active", active);
    }
    if (str_parms_get_str(query, "dsee_hx_format", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "dsee_hx_format", fmt);
    }
    if (str_parms_get_str(query, "dsee_hx_bitrate", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "dsee_hx_bitrate", br);
    }
    if (str_parms_get_str(query, "dsee_upscale_rate", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "dsee_upscale_rate", g_upscale_rate);
    }
    if (str_parms_get_str(query, "is_dsee_prioritized", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "is_dsee_prioritized",
                          is_prioritized_app_locked() ? 1 : 0);
    }
    if (str_parms_get_str(query, "360ra_upmix_headphone", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "360ra_upmix_headphone", g_upmix_headphone);
    }
    if (str_parms_get_str(query, "isUpmixSupportedPkg", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "isUpmixSupportedPkg",
                          is_prioritized_app_locked() ? 1 : 0);
    }
    if (str_parms_get_str(query, "audio_playback_effect_supported_apps_exclude_preset", val,
                          sizeof(val)) >= 0) {
        load_app_lists_locked();
        str_parms_add_str(reply, "audio_playback_effect_supported_apps_exclude_preset",
                          join_csv_apps(g_exclude_apps).c_str());
    }
    if (str_parms_get_str(query, "audio_playback_effect_supported_apps_user_registed", val,
                          sizeof(val)) >= 0) {
        load_app_lists_locked();
        str_parms_add_str(reply, "audio_playback_effect_supported_apps_user_registed",
                          join_csv_apps(g_user_apps).c_str());
    }
    sony_wind_nr_get_parameters(q, r);
    return 0;
}

void sony_dsee_stream_open(Stream *s, pal_stream_callback cb, uint64_t cookie) {
    sony_wind_nr_stream_in_open(s, cb, cookie);
    if (!s) return;
    struct pal_stream_attributes a = {};
    if (s->getStreamAttributes(&a) != 0 || a.direction != PAL_AUDIO_OUTPUT) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_lock);
    if (find_stream_locked(s)) return;
    auto *ds = new DseeStream();
    ds->stream = s;
    ds->cb = cb;
    ds->cookie = cookie;
    ds->active = g_dsee_active;
    ds->format = g_dsee_format;
    ds->bitrate = g_dsee_bitrate;
    g_streams.push_back(ds);
}

void sony_dsee_stream_close(Stream *s) {
    sony_wind_nr_stream_in_close(s);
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

/* ---------- 5 symbol mo rong theo dung bo 1VII (state-only) ---------- */

int sony_dsee_stream_get_active(Stream *s) {
    if (!s) return 0;
    std::lock_guard<std::mutex> lock(g_lock);
    DseeStream *ds = find_stream_locked(s);
    return ds ? ds->active : g_dsee_active;
}

int sony_dsee_stream_get_bitrate(Stream *s) {
    if (!s) return 0;
    std::lock_guard<std::mutex> lock(g_lock);
    DseeStream *ds = find_stream_locked(s);
    return ds ? ds->bitrate : g_dsee_bitrate;
}

int sony_dsee_stream_get_format(Stream *s) {
    if (!s) return 0;
    std::lock_guard<std::mutex> lock(g_lock);
    DseeStream *ds = find_stream_locked(s);
    return ds ? ds->format : g_dsee_format;
}

int sony_dsee_stream_get_setting(Stream *s) {
    /* 1VII: setting cua stream = trang thai dsee_hx_state toan cuc */
    (void)s;
    std::lock_guard<std::mutex> lock(g_lock);
    return g_enabled ? 1 : 0;
}

int sony_dsee_stream_set_parameters(Stream *s, void *parms) {
    if (!s || !parms) return -EINVAL;
    auto *p = static_cast<struct str_parms *>(parms);
    std::lock_guard<std::mutex> lock(g_lock);
    DseeStream *ds = find_stream_locked(s);
    if (!ds) return -ENOENT;

    int val = 0;
    if (str_parms_get_int(p, "dsee_hx_active", &val) >= 0) {
        ds->active = val;
    }
    if (str_parms_get_int(p, "dsee_hx_format", &val) >= 0) {
        ds->format = val;
    }
    if (str_parms_get_int(p, "dsee_hx_bitrate", &val) >= 0) {
        ds->bitrate = val;
    }
    return 0;
}

#endif /* SONYDSEE_EXT */
