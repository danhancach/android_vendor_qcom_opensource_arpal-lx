/*
 * Trien khai DSEE Ultimate cho QTI PAL (port toi gian tu stock Sony pdx237)
 * Luu y: khac stock o cho drain/flush chi xa noi bo wrapper, khong ghi du lieu du thua.
 */

#define LOG_TAG "SonyDSEE"

#include "SonyDseeExt.h"

#ifdef SONYDSEE_EXT

#include <algorithm>
#include <atomic>
#include <cutils/properties.h>
#include <cutils/str_parms.h>
#include <errno.h>
#include <log/log.h>
#include <mutex>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <string.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#include "Device.h"
#include "PalCommon.h"
#include "PalDefs.h"
#include "ResourceManager.h"
#include "Stream.h"

namespace {

constexpr const char *kXmlWhitelistPath = "/vendor/etc/audio_app_white_list.xml";
constexpr const char *kParamFileFmt = "/data/vendor/audio/dsee_params_%u";
constexpr const char *kParamFallbackFmt = "/data/vendor/misc/audio/dsee_params_%u";
constexpr size_t kDseeOutBufSize = 0x3c000;
constexpr uint32_t kDseeLatencyMs = 74;

struct CodecClientInfo {
    uint32_t codec_format = 1;
    int32_t avg_bitrate = -1;
};

struct DseeStream {
    Stream *stream = nullptr;
    pal_stream_callback cb = nullptr;
    uint64_t cookie = 0;
    struct pal_stream_attributes src = {};
    struct pal_stream_attributes dst = {};
    struct pal_device dev = {};
    void *handle = nullptr;
    bool need_switch = false;
    bool failed = false;
};

std::mutex g_lock;
bool g_initialized = false;
/* Trang thai 360 Upmix headphone: 0 = tat, 1..3 = profile (music/cinema/auto) */
int g_upmix_headphone = 0;
bool g_enabled = false;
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
constexpr const char *kAppListFile = "/data/vendor/audio/sony_effect_apps.conf";
constexpr const char *kAppListFallback = "/data/vendor/misc/audio/sony_effect_apps.conf";
std::unordered_map<int32_t, CodecClientInfo> g_codec_clients;
std::vector<DseeStream *> g_streams;
std::atomic<uint64_t> g_invalidate_seq{0};

/* Chuyen pal_audio_fmt_t sang ma dinh dang dich cua wrapper */
int32_t map_dst_fmt(pal_audio_fmt_t fmt) {
    switch (fmt) {
        case PAL_AUDIO_FMT_PCM_S16_LE:
            return 1;
        case PAL_AUDIO_FMT_PCM_S8:
            return 2;
        case PAL_AUDIO_FMT_PCM_S32_LE:
            return 3;
        case PAL_AUDIO_FMT_PCM_S24_3LE:
            return 4;
        case PAL_AUDIO_FMT_PCM_S24_LE:
            return 6;
        default:
            return -1;
    }
}

uint32_t get_dsee_sample_rate(pal_device_id_t dev_id, uint32_t dev_sr) {
    if (dev_id == PAL_DEVICE_OUT_WIRED_HEADSET ||
        dev_id == PAL_DEVICE_OUT_WIRED_HEADPHONE) {
        return 192000;
    }
    if (dev_id == PAL_DEVICE_OUT_SPEAKER) {
        return 48000;
    }
    if (dev_id == PAL_DEVICE_OUT_BLUETOOTH_A2DP ||
        dev_id == PAL_DEVICE_OUT_BLUETOOTH_BLE ||
        dev_id == PAL_DEVICE_OUT_BLUETOOTH_BLE_BROADCAST) {
        return (dev_sr <= 48000) ? 48000 : 96000;
    }
    return 0;
}

bool read_dsee_param_file(uint32_t user_id) {
    char path[128];
    const char *fmts[2] = {kParamFileFmt, kParamFallbackFmt};
    for (const char *fmt : fmts) {
        snprintf(path, sizeof(path), fmt, user_id);
        FILE *fp = fopen(path, "r");
        if (!fp) continue;
        int val = 0;
        int matched = fscanf(fp, "dsee_hx_state:%d", &val);
        fclose(fp);
        if (matched == 1) {
            ALOGI("%s: loaded %s -> %d", __func__, path, val != 0);
            return val != 0;
        }
    }
    return false;
}

void save_dsee_param_file(uint32_t user_id, bool state) {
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
    fprintf(fp, "dsee_hx_state:%d\n", state ? 1 : 0);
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

bool is_available_stream(Stream *s, struct pal_device *dev_out,
                         struct pal_media_config *cfg_out) {
    if (!s) return false;
    struct pal_stream_attributes a = {};
    if (s->getStreamAttributes(&a) != 0) return false;
    if (a.direction != PAL_AUDIO_OUTPUT) return false;
    if (a.type != PAL_STREAM_PCM_OFFLOAD || static_cast<uint32_t>(a.flags) != 0) {
        return false;
    }
    if (a.out_media_config.aud_fmt_id != PAL_AUDIO_FMT_PCM_S16_LE ||
        a.out_media_config.sample_rate > 48000 ||
        (a.out_media_config.ch_info.channels != 1 &&
         a.out_media_config.ch_info.channels != 2)) {
        return false;
    }

    std::vector<std::shared_ptr<Device>> devs;
    if (s->getAssociatedDevices(devs) != 0) return false;

    int match_count = 0;
    struct pal_device matched_dev = {};
    for (auto &d : devs) {
        if (!d) continue;
        struct pal_device dattr = {};
        if (d->getDeviceAttributes(&dattr, s) != 0) continue;
        bool ok = false;
        if (dattr.id == PAL_DEVICE_OUT_SPEAKER ||
            dattr.id == PAL_DEVICE_OUT_WIRED_HEADSET ||
            dattr.id == PAL_DEVICE_OUT_WIRED_HEADPHONE) {
            ok = true;
        } else if ((dattr.id == PAL_DEVICE_OUT_BLUETOOTH_A2DP ||
                    dattr.id == PAL_DEVICE_OUT_BLUETOOTH_BLE ||
                    dattr.id == PAL_DEVICE_OUT_BLUETOOTH_BLE_BROADCAST) &&
                   dattr.config.sample_rate > 16000) {
            ok = true;
        }
        if (ok) {
            ++match_count;
            matched_dev = dattr;
        }
    }
    if (match_count != 1) return false;

    if (dev_out) *dev_out = matched_dev;
    if (cfg_out) *cfg_out = matched_dev.config;
    return true;
}

void destroy_handle(DseeStream *ds) {
    if (ds->handle) {
        deleteSonyDseeHx(ds->handle);
        ds->handle = nullptr;
    }
}

void create_dsee_handle_locked(DseeStream *ds, const struct pal_device &dev) {
    destroy_handle(ds);
    uint32_t out_rate = get_dsee_sample_rate(dev.id, dev.config.sample_rate);
    if (out_rate == 0) return;

    uint32_t codec_fmt = 1;
    int32_t avg_bitrate = -1;
    auto it = g_codec_clients.find(g_playing_uid);
    if (it != g_codec_clients.end()) {
        codec_fmt = it->second.codec_format;
        avg_bitrate = it->second.avg_bitrate;
    }

    if (codec_fmt < 2) avg_bitrate = -1;
    uint32_t wrapper_codec_fmt = ((codec_fmt >> 24) == 4) ? 0x4000000u : codec_fmt;

    size_t in_sz = 0, in_cnt = 0, out_sz = 0, out_cnt = 0;
    ds->stream->getBufInfo(&in_sz, &in_cnt, &out_sz, &out_cnt);
    uint32_t fragment_size = (out_sz > 0) ? static_cast<uint32_t>(out_sz) : 14208u;

    ds->dst = ds->src;
    ds->dst.out_media_config.sample_rate = out_rate;
    ds->dst.out_media_config.bit_width = 32;
    ds->dst.out_media_config.aud_fmt_id = PAL_AUDIO_FMT_PCM_S32_LE;
    ds->dev = dev;

    int32_t src_fmt = map_dst_fmt(ds->src.out_media_config.aud_fmt_id);
    uint16_t ch = ds->src.out_media_config.ch_info.channels;
    uint32_t in_rate = ds->src.out_media_config.sample_rate;
    ds->handle = createSonyDseeHx(static_cast<int32_t>(in_rate),
                                  static_cast<int32_t>(out_rate),
                                  wrapper_codec_fmt, avg_bitrate,
                                  fragment_size, ch, src_fmt);
    if (!ds->handle) {
        ALOGE("%s: createSonyDseeHx that bai (in=%u out=%u codec=0x%x br=%d frag=%u ch=%u fmt=%d)",
              __func__, in_rate, out_rate, wrapper_codec_fmt, avg_bitrate,
              fragment_size, ch, src_fmt);
        ds->failed = true;
        ds->need_switch = false;
        return;
    }
    ds->failed = false;
    ds->need_switch =
        (memcmp(&ds->src, &ds->dst, sizeof(ds->src)) != 0);
    ALOGI("%s: dsee_sample_rate: %u (in=%u, ch=%u, dev=%d, switch=%d)",
          __func__, out_rate, in_rate, ch, dev.id, ds->need_switch ? 1 : 0);
}

void request_invalidate_out_track_locked() {
    if (property_get_bool("vendor.audio.invalidate_skip", false)) {
        return;
    }
    uint64_t req_id = ++g_invalidate_seq;
    std::thread([req_id]() {
        int32_t before_ms =
            property_get_int32("vendor.audio.invalidate_sleep_before", 0);
        if (before_ms > 0) usleep(static_cast<useconds_t>(before_ms) * 1000);

        if (g_invalidate_seq.load() != req_id) return;

        struct Target {
            Stream *stream;
            pal_stream_callback cb;
            uint64_t cookie;
        };
        std::vector<Target> targets;
        {
            std::lock_guard<std::mutex> lock(g_lock);
            for (DseeStream *ds : g_streams) {
                if (ds->cb) {
                    targets.push_back({ds->stream, ds->cb, ds->cookie});
                }
            }
        }
        for (const auto &t : targets) {
            if (g_invalidate_seq.load() != req_id) return;
            t.cb(reinterpret_cast<pal_stream_handle_t *>(t.stream),
                 PAL_STREAM_CBK_EVENT_ERROR, nullptr, 0, t.cookie);
        }

        int32_t after_ms =
            property_get_int32("vendor.audio.invalidate_sleep_after", 0);
        if (after_ms > 0) usleep(static_cast<useconds_t>(after_ms) * 1000);
        ALOGI("%s: invalidate_out_track completed req_id=%llu", __func__,
              static_cast<unsigned long long>(req_id));
    }).detach();
}

bool switch_stream_config(Stream *s, struct pal_stream_attributes target_attr) {
    std::shared_ptr<ResourceManager> rm = ResourceManager::getInstance();
    if (!rm) return false;

    size_t vol_sz = sizeof(uint32_t) +
                    sizeof(struct pal_channel_vol_kv) * PAL_MAX_CHANNELS_SUPPORTED;
    auto *vol = static_cast<struct pal_volume_data *>(calloc(1, vol_sz));
    auto *vol_nudge = static_cast<struct pal_volume_data *>(calloc(1, vol_sz));
    bool has_vol = (vol && vol_nudge && s->getVolumeData(vol) == 0 &&
                    vol->no_of_volpair > 0 &&
                    vol->no_of_volpair <= PAL_MAX_CHANNELS_SUPPORTED);
    if (has_vol) {
        memcpy(vol_nudge, vol, vol_sz);
        uint32_t n = std::min<uint32_t>(vol_nudge->no_of_volpair, 2);
        for (uint32_t i = 0; i < n; ++i) {
            float v = vol_nudge->volume_pair[i].vol - 0.1f;
            vol_nudge->volume_pair[i].vol = (v > 0.0f) ? v : 0.0f;
        }
    }

    size_t out_buf_cnt = 2;
    size_t dummy = 0;
    s->getBufInfo(&dummy, &dummy, &dummy, &out_buf_cnt);
    if (out_buf_cnt == 0) out_buf_cnt = 2;

    s->stop();
    s->close();
    s->setStreamAttributes(&target_attr);

    std::vector<std::shared_ptr<Device>> devs;
    if (s->getAssociatedDevices(devs) == 0) {
        for (auto &dev : devs) {
            if (!dev) continue;
            struct pal_device dattr = {};
            if (dev->getDeviceAttributes(&dattr, s) != 0) continue;
            if (dattr.id == PAL_DEVICE_OUT_SPEAKER ||
                dattr.id == PAL_DEVICE_OUT_WIRED_HEADSET ||
                dattr.id == PAL_DEVICE_OUT_WIRED_HEADPHONE ||
                dattr.id == PAL_DEVICE_OUT_BLUETOOTH_A2DP ||
                dattr.id == PAL_DEVICE_OUT_BLUETOOTH_BLE ||
                dattr.id == PAL_DEVICE_OUT_BLUETOOTH_BLE_BROADCAST) {
                rm->getDeviceConfig(&dattr, &target_attr);
                if (rm->updateDeviceConfig(&dev, &dattr, &target_attr)) {
                    ALOGI("%s: Device config updated", __func__);
                }
            }
        }
    }

    int32_t status = s->open();
    if (status == 0) {
        pal_buffer_config_t out_cfg = {};
        out_cfg.buf_count = out_buf_cnt;
        out_cfg.buf_size = kDseeOutBufSize;
        out_cfg.max_metadata_size = 0;
        s->setBufInfo(nullptr, &out_cfg);
        status = s->start();
    }
    if (status == 0 && has_vol) {
        s->setVolume(vol_nudge);
        s->setVolume(vol);
    }

    free(vol);
    free(vol_nudge);
    return status == 0;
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
        destroy_handle(ds);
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
        bool next_state = read_dsee_param_file(g_user_id);
        if (next_state != g_enabled) {
            g_enabled = next_state;
            request_invalidate_out_track_locked();
        }
    }
    if (str_parms_get_int(parms, "user_removed", &val) >= 0 && val >= 0) {
        remove_dsee_param_file(static_cast<uint32_t>(val));
    }
    if (str_parms_get_int(parms, "dsee_hx_state", &val) >= 0) {
        if (val >= 0 && val < 2) {
            bool next_state = (val != 0);
            if (next_state != g_enabled) {
                g_enabled = next_state;
                save_dsee_param_file(g_user_id, g_enabled);
                request_invalidate_out_track_locked();
                ALOGI("%s: update dsee_hx_state to %d", __func__,
                      g_enabled ? 1 : 0);
            }
        } else {
            ALOGE("%s: dsee_hx_state invalid state %d", __func__, val);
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
    return 0;
}

int sony_dsee_get_param(void *q, void *r) {
    if (!q || !r) return 0;
    auto *query = static_cast<struct str_parms *>(q);
    auto *reply = static_cast<struct str_parms *>(r);
    std::lock_guard<std::mutex> lock(g_lock);

    char val[256] = {};
    if (str_parms_get_str(query, "dsee_ultimate_supported", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "dsee_ultimate_supported", 1);
    }
    if (str_parms_get_str(query, "dsee_hx_state", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "dsee_hx_state", g_enabled ? 1 : 0);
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
    return 0;
}

void sony_dsee_stream_open(Stream *s, pal_stream_callback cb, uint64_t cookie) {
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
    ds->src = a;
    ds->dst = a;
    g_streams.push_back(ds);
    ALOGI("%s: dsee_stream_open stream=%p type=%d sr=%u", __func__, s, a.type,
          a.out_media_config.sample_rate);
}

void sony_dsee_stream_close(Stream *s) {
    if (!s) return;
    std::lock_guard<std::mutex> lock(g_lock);
    for (auto it = g_streams.begin(); it != g_streams.end(); ++it) {
        if ((*it)->stream == s) {
            DseeStream *ds = *it;
            g_streams.erase(it);
            destroy_handle(ds);
            delete ds;
            ALOGI("%s: dsee_close stream=%p", __func__, s);
            return;
        }
    }
}

void sony_dsee_stream_start(Stream *s) {
    if (!s) return;
    struct pal_device dev = {};
    struct pal_media_config cfg = {};
    if (!is_available_stream(s, &dev, &cfg)) return;

    std::lock_guard<std::mutex> lock(g_lock);
    DseeStream *ds = find_stream_locked(s);
    if (!ds || !g_enabled) return;
    ALOGI("%s: dsee_stream_start stream=%p dev=%d", __func__, s, dev.id);
    create_dsee_handle_locked(ds, dev);
}

void sony_dsee_stream_drain(Stream *s) {
    if (!s) return;
    std::lock_guard<std::mutex> lock(g_lock);
    DseeStream *ds = find_stream_locked(s);
    if (!ds || !ds->handle) return;
    void *o = nullptr;
    size_t o_len = 0;
    drainSonyDseeHx(ds->handle, &o, &o_len);
    ALOGD("%s: drained %zu bytes (chi xa noi bo)", __func__, o_len);
}

void sony_dsee_stream_flush(Stream *s) {
    if (!s) return;
    std::lock_guard<std::mutex> lock(g_lock);
    DseeStream *ds = find_stream_locked(s);
    if (!ds || !ds->handle) return;
    void *o = nullptr;
    size_t o_len = 0;
    drainSonyDseeHx(ds->handle, &o, &o_len);
    ALOGD("%s: flushed %zu bytes", __func__, o_len);
}

void sony_dsee_stream_update_devices(Stream *s) {
    if (!s) return;
    std::lock_guard<std::mutex> lock(g_lock);
    DseeStream *ds = find_stream_locked(s);
    if (!ds) return;
    struct pal_stream_attributes cur = {};
    if (s->getStreamAttributes(&cur) == 0 &&
        memcmp(&cur, &ds->src, sizeof(cur)) != 0) {
        ds->need_switch = true;
    }
}

bool sony_dsee_stream_write(Stream *s, struct pal_buffer *buf,
                            struct pal_buffer *out) {
    if (!s || !buf || !buf->buffer || !out) return false;
    out->buffer = nullptr;
    out->size = 0;

    bool do_switch = false;
    struct pal_stream_attributes target_attr = {};
    {
        std::lock_guard<std::mutex> lock(g_lock);
        DseeStream *ds = find_stream_locked(s);
        if (!g_enabled || !ds || ds->failed) return false;
        if (!ds->handle) {
            struct pal_device dev = {};
            if (is_available_stream(s, &dev, nullptr)) {
                create_dsee_handle_locked(ds, dev);
            }
        }
        if (!ds->handle) return false;
        if (ds->need_switch) {
            do_switch = true;
            target_attr = ds->dst;
        }
    }

    if (do_switch) {
        bool switched = switch_stream_config(s, target_attr);
        std::lock_guard<std::mutex> lock(g_lock);
        DseeStream *ds = find_stream_locked(s);
        if (!ds) return false;
        if (switched) {
            ds->need_switch = false;
            ds->src = target_attr;
        } else {
            ALOGE("%s: switch_stream_config that bai", __func__);
            ds->failed = true;
            return false;
        }
    }

    std::lock_guard<std::mutex> lock(g_lock);
    DseeStream *ds = find_stream_locked(s);
    if (!g_enabled || !ds || !ds->handle || ds->failed) return false;

    const void *in_ptr = buf->buffer + buf->offset;
    void *o = nullptr;
    size_t o_len = 0;
    if (!processSonyDseeHx(ds->handle, in_ptr, buf->size, &o, &o_len)) {
        ALOGE("%s: processSonyDseeHx loi", __func__);
        ds->failed = true;
        return false;
    }

    *out = *buf;
    out->buffer = static_cast<uint8_t *>(o);
    out->size = o_len;
    out->offset = 0;
    return true;
}

uint32_t sony_dsee_stream_get_latency(Stream *s) {
    if (!is_available_stream(s, nullptr, nullptr)) return 0;
    std::lock_guard<std::mutex> lock(g_lock);
    DseeStream *ds = find_stream_locked(s);
    if (!g_enabled || !ds || !ds->handle || ds->failed) return 0;
    return kDseeLatencyMs;
}

#endif /* SONYDSEE_EXT */
