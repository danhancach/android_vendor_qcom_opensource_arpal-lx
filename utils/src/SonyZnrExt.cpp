/*
 * S3 passthrough: nap libznrwrapper.so (AELI), tao effect, SET_CONFIG, SET_PARAM
 * (primary + back table), SET_DEVICE va goi process() tren buffer doc (chua ghi output).
 */

#define LOG_TAG "SonyZnr"

#include "SonyZnrExt.h"

#ifdef SONYDSEE_EXT

#include <cutils/properties.h>
#include <dlfcn.h>
#include <errno.h>
#include <hardware/audio_effect.h>
#include <log/log.h>
#include <algorithm>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

#include "Device.h"
#include "Stream.h"

namespace {

constexpr const char *kPropMode = "persist.vendor.sony.znr.mode";
constexpr const char *kPropRunningStatus = "vendor.camera.running_status";
constexpr const char *kPropSensorName = "vendor.camera.sensor.name";
constexpr const char *kZnrDir = "/vendor/etc/zoom_noise_reduction";
constexpr const char *kParamXml = "/vendor/etc/zoom_noise_reduction/znr_parameter.xml";
constexpr const char *kParamBackXml = "/vendor/etc/zoom_noise_reduction/znr_parameter_back.xml";
constexpr const char *kZnrCorePath = "/vendor/lib64/libznr.so";
constexpr const char *kZnrWrapperPath = "/vendor/lib64/soundfx/libznrwrapper.so";

const effect_uuid_t kZnrLegacyUuid = {
    0xb8a031e0, 0x6bbf, 0x11e5, 0xb9ef, {0x00, 0x02, 0xa5, 0xd5, 0xc5, 0x1b}
};

typedef int (*LegacyEffectCreateFn)(const effect_uuid_t *uuid, int32_t sessionId, int32_t ioId,
                                    effect_handle_t *pHandle);
typedef int (*LegacyEffectReleaseFn)(effect_handle_t handle);

struct ZnrEntry {
    std::string cameras;
    std::string actuator;
    int sampleRate = 0;
    std::string file;
};

struct ZnrLib {
    bool tried = false;
    void *coreHandle = nullptr;
    void *wrapperHandle = nullptr;
    LegacyEffectCreateFn createFn = nullptr;
    LegacyEffectReleaseFn releaseFn = nullptr;
};

struct ZnrSession {
    Stream *stream = nullptr;
    effect_handle_t handle = nullptr;
    std::string primaryTable;
    std::string backTable;
    uint32_t sampleRate = 0;
    uint32_t channels = 0;
    uint32_t bitWidth = 0;
    uint32_t streamType = 0;
    uint32_t deviceMask = 0;
    int devId = -1;
    bool cameraOn = false;
    bool pcm16 = false;
    bool enabled = false;
    bool loggedFirst = false;
    bool loggedApply = false;
    bool loggedOddSize = false;
    uint64_t procCount = 0;
    uint64_t applyCount = 0;
    uint64_t errCount = 0;
    uint32_t blkLogged = 0;
    std::vector<int16_t> scratch;
};

std::mutex g_lock;
bool g_loaded = false;
ZnrLib g_lib;
std::vector<ZnrEntry> g_primaryTables;
std::vector<ZnrEntry> g_backTables;
std::vector<ZnrSession> g_sessions;

std::string extract_attr(const std::string &line, const char *key) {
    std::string pat = std::string(key) + "=\"";
    size_t pos = line.find(pat);
    if (pos == std::string::npos) return {};
    pos += pat.size();
    size_t end = line.find('"', pos);
    if (end == std::string::npos) return {};
    return line.substr(pos, end - pos);
}

std::vector<ZnrEntry> load_tables(const char *path) {
    std::vector<ZnrEntry> out;
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        ALOGW("%s: khong mo duoc %s", __func__, path);
        return out;
    }
    std::string content;
    content.reserve(8192);
    char buf[4096];
    size_t total = 0;
    while (total < 262144) {
        size_t n = fread(buf, 1, sizeof(buf), fp);
        if (n == 0) break;
        content.append(buf, n);
        total += n;
    }
    fclose(fp);

    std::istringstream iss(content);
    std::string line, curCameras, curActuator;
    while (std::getline(iss, line)) {
        if (line.find("<noise ") != std::string::npos) {
            curCameras = extract_attr(line, "cameras");
        } else if (line.find("<rec_info ") != std::string::npos) {
            curActuator = extract_attr(line, "actuator");
        } else if (line.find("<noise_param") != std::string::npos) {
            std::string srStr = extract_attr(line, "sample_rate");
            size_t gt = line.find('>');
            size_t lt = (gt != std::string::npos) ? line.find("</noise_param>", gt + 1) : std::string::npos;
            if (!srStr.empty() && gt != std::string::npos && lt != std::string::npos) {
                ZnrEntry e;
                e.cameras = curCameras;
                e.actuator = curActuator;
                e.sampleRate = atoi(srStr.c_str());
                e.file = line.substr(gt + 1, lt - (gt + 1));
                out.push_back(std::move(e));
            }
        }
    }
    return out;
}

void ensure_loaded_locked() {
    if (g_loaded) return;
    g_primaryTables = load_tables(kParamXml);
    g_backTables = load_tables(kParamBackXml);
    g_loaded = true;
    ALOGI("%s: nap XML primary=%zu back=%zu", __func__,
          g_primaryTables.size(), g_backTables.size());
}

bool load_znr_libs_locked() {
    if (g_lib.tried) {
        return g_lib.createFn != nullptr && g_lib.releaseFn != nullptr;
    }
    g_lib.tried = true;
    // Nap libznr.so truoc voi RTLD_GLOBAL theo dung thu tu phu thuoc cua wrapper
    g_lib.coreHandle = dlopen(kZnrCorePath, RTLD_NOW | RTLD_GLOBAL);
    if (!g_lib.coreHandle) {
        ALOGW("%s: dlopen %s canh bao: %s", __func__, kZnrCorePath,
              dlerror() ? dlerror() : "unknown");
    }
    g_lib.wrapperHandle = dlopen(kZnrWrapperPath, RTLD_NOW | RTLD_LOCAL);
    if (!g_lib.wrapperHandle) {
        ALOGE("%s: dlopen failed %s: %s", __func__, kZnrWrapperPath,
              dlerror() ? dlerror() : "unknown");
        return false;
    }
    g_lib.createFn = reinterpret_cast<LegacyEffectCreateFn>(
        dlsym(g_lib.wrapperHandle, "EffectCreate"));
    g_lib.releaseFn = reinterpret_cast<LegacyEffectReleaseFn>(
        dlsym(g_lib.wrapperHandle, "EffectRelease"));
    if (!g_lib.createFn || !g_lib.releaseFn) {
        ALOGE("%s: thieu EffectCreate/EffectRelease trong %s", __func__, kZnrWrapperPath);
        g_lib.createFn = nullptr;
        g_lib.releaseFn = nullptr;
        return false;
    }
    ALOGI("%s: AELI nap thanh cong (%s)", __func__, kZnrWrapperPath);
    return true;
}

bool cameras_match(const std::string &entryCameras, const std::string &sensorProp) {
    if (entryCameras == "default") return true;
    // Khi HAL khong doc duoc vendor.camera.sensor.name (SELinux), coi nhu wildcard de khop theo actuator
    if (sensorProp.empty()) return entryCameras != "default";
    std::istringstream iss(sensorProp);
    std::string tok;
    while (iss >> tok) {
        if (entryCameras.find(tok) != std::string::npos) return true;
    }
    return false;
}

std::string pick_table(const std::vector<ZnrEntry> &entries, const std::string &sensorProp,
                       const std::string &actuatorProp, int sr) {
    if (entries.empty()) return {};
    int targetSr = (sr == 44100) ? 44100 : 48000;

    // Uu tien 1: khop ca sensor camera va actuator
    for (const auto &e : entries) {
        if (e.sampleRate == targetSr && e.actuator == actuatorProp &&
            cameras_match(e.cameras, sensorProp)) {
            return std::string(kZnrDir) + "/" + e.file;
        }
    }
    // Uu tien 2: khop sensor camera va actuator="default"
    for (const auto &e : entries) {
        if (e.sampleRate == targetSr && e.actuator == "default" &&
            cameras_match(e.cameras, sensorProp)) {
            return std::string(kZnrDir) + "/" + e.file;
        }
    }
    // Uu tien 3: cameras="default" va actuator="default"
    for (const auto &e : entries) {
        if (e.sampleRate == targetSr && e.cameras == "default" && e.actuator == "default") {
            return std::string(kZnrDir) + "/" + e.file;
        }
    }
    // Fallback cuoi: entry dau tien cung sample rate
    for (const auto &e : entries) {
        if (e.sampleRate == targetSr) {
            return std::string(kZnrDir) + "/" + e.file;
        }
    }
    return std::string(kZnrDir) + "/" + entries.front().file;
}

void pick_table_pair(const std::string &sensorProp, const std::string &actuatorProp, int sr,
                     std::string *primaryOut, std::string *backOut) {
    *primaryOut = pick_table(g_primaryTables, sensorProp, actuatorProp, sr);
    *backOut = pick_table(g_backTables, sensorProp, actuatorProp, sr);
}

bool prop_is_active(const char *value) {
    if (!value || value[0] == '\0') return false;
    for (const char *p = value; *p != '\0'; ++p) {
        if (*p != '0') return true;
    }
    return false;
}

bool znr_should_apply(const ZnrSession &sess, int mode) {
    if (mode < 2) return false;
    if (!sess.handle || !(*sess.handle)->process || !sess.pcm16 || !sess.enabled) return false;
    if (sess.bitWidth != 16 || sess.channels != 2) return false;
    if (sess.sampleRate != 44100 && sess.sampleRate != 48000) return false;
    if (sess.devId != PAL_DEVICE_IN_HANDSET_MIC && sess.devId != PAL_DEVICE_IN_SPEAKER_MIC) {
        return false;
    }
    return sess.cameraOn;
}

void log_block_stats(const int16_t *in, const int16_t *out, size_t frames, int devId) {
    if (!in || !out || frames == 0) return;
    double sumIn = 0.0, sumOut = 0.0, sumDiff = 0.0;
    double sumLrIn = 0.0, sumLIn = 0.0, sumRIn = 0.0;
    double sumLrOut = 0.0, sumLOut = 0.0, sumROut = 0.0;
    for (size_t i = 0; i < frames; ++i) {
        const double li = in[2 * i];
        const double ri = in[2 * i + 1];
        const double lo = out[2 * i];
        const double ro = out[2 * i + 1];
        const double dl = lo - li;
        const double dr = ro - ri;
        sumIn += li * li + ri * ri;
        sumOut += lo * lo + ro * ro;
        sumDiff += dl * dl + dr * dr;
        sumLrIn += li * ri;
        sumLIn += li * li;
        sumRIn += ri * ri;
        sumLrOut += lo * ro;
        sumLOut += lo * lo;
        sumROut += ro * ro;
    }
    const double nSamples = static_cast<double>(frames) * 2.0;
    const int inRms = static_cast<int>(std::sqrt(sumIn / nSamples));
    const int outRms = static_cast<int>(std::sqrt(sumOut / nSamples));
    const int diffRms = static_cast<int>(std::sqrt(sumDiff / nSamples));
    const double denIn = std::sqrt(sumLIn * sumRIn);
    const double denOut = std::sqrt(sumLOut * sumROut);
    const int cIn = (denIn > 0.0) ? static_cast<int>(std::llround(100.0 * sumLrIn / denIn)) : 0;
    const int cOut = (denOut > 0.0) ? static_cast<int>(std::llround(100.0 * sumLrOut / denOut)) : 0;
    const int aIn = std::abs(cIn);
    const int aOut = std::abs(cOut);
    ALOGI("sony_znr_process: blk frames=%zu dev=%d inRms=%d outRms=%d diffRms=%d "
          "corrIn=%s%d.%02d corrOut=%s%d.%02d",
          frames, devId, inRms, outRms, diffRms,
          (cIn < 0) ? "-" : "", aIn / 100, aIn % 100,
          (cOut < 0) ? "-" : "", aOut / 100, aOut % 100);
}

}  // namespace

void sony_znr_stream_open(Stream *s) {
    if (!s) return;
    // wsr-debt: ceiling=ZNR chi bat qua persist.vendor.sony.znr.mode va tao inline trong PAL;
    // upgrade=forward add/remove effect ZNR tu StreamInPrimary::addEffect xuong pal_set_param(1007) nhu HIDL stock.
    int mode = property_get_int32(kPropMode, 0);
    if (mode < 1) return;

    struct pal_stream_attributes a = {};
    if (s->getStreamAttributes(&a) != 0 || a.direction != PAL_AUDIO_INPUT) {
        return;
    }

    int devId = -1;
    std::vector<std::shared_ptr<Device>> devs;
    if (s->getPalDevices(devs) == 0) {
        for (const auto &dev : devs) {
            if (!dev) continue;
            struct pal_device dattr = {};
            if (dev->getDeviceAttributes(&dattr, s) == 0) {
                if (dattr.id == PAL_DEVICE_IN_SPEAKER_MIC) {
                    devId = dattr.id;
                    break;
                }
                if (devId < 0 || dattr.id == PAL_DEVICE_IN_HANDSET_MIC) {
                    devId = dattr.id;
                }
            }
        }
    }

    char sensorBuf[PROPERTY_VALUE_MAX] = {};
    char actBuf[PROPERTY_VALUE_MAX] = {};
    property_get(kPropSensorName, sensorBuf, "");
    property_get(kPropRunningStatus, actBuf, "");

    const uint32_t sr = a.in_media_config.sample_rate;
    const uint32_t ch = a.in_media_config.ch_info.channels;
    const uint32_t bw = a.in_media_config.bit_width;
    const uint32_t inDevMask = (devId == PAL_DEVICE_IN_SPEAKER_MIC) ? 0x80000080u : 0x80000004u;

    std::lock_guard<std::mutex> lock(g_lock);
    ensure_loaded_locked();

    ZnrSession sess;
    sess.stream = s;
    sess.sampleRate = sr;
    sess.channels = ch;
    sess.bitWidth = bw;
    sess.streamType = static_cast<uint32_t>(a.type);
    sess.deviceMask = inDevMask;
    sess.devId = devId;
    sess.cameraOn = prop_is_active(actBuf);
    pick_table_pair(sensorBuf, actBuf, static_cast<int>(sr), &sess.primaryTable, &sess.backTable);

    int createRet = -1;
    int cfgRet = -1;
    int cfgReply = -1;
    int paramFileRet = -1;
    int paramFileReply = -1;
    int devRet = -1;
    int devReply = -1;
    int paramModeRet = -1;
    int paramModeReply = -1;
    int enRet = -1;
    int enReply = -1;

    if (load_znr_libs_locked()) {
        createRet = g_lib.createFn(&kZnrLegacyUuid, 0, 0, &sess.handle);
        if (createRet == 0 && sess.handle && (*sess.handle)->command) {
            int32_t reply = -1;
            uint32_t replySize = sizeof(reply);
            (*sess.handle)->command(sess.handle, EFFECT_CMD_INIT, 0, nullptr, &replySize, &reply);

            effect_config_t cfg = {};
            cfg.inputCfg.samplingRate = (sr == 44100) ? 44100u : 48000u;
            cfg.inputCfg.channels = AUDIO_CHANNEL_IN_STEREO;
            cfg.inputCfg.format = AUDIO_FORMAT_PCM_16_BIT;
            cfg.inputCfg.accessMode = EFFECT_BUFFER_ACCESS_WRITE;
            cfg.inputCfg.mask = EFFECT_CONFIG_ALL;
            cfg.outputCfg = cfg.inputCfg;

            reply = -1;
            replySize = sizeof(reply);
            cfgRet = (*sess.handle)->command(sess.handle, EFFECT_CMD_SET_CONFIG, sizeof(cfg), &cfg,
                                             &replySize, &reply);
            cfgReply = reply;
            sess.pcm16 = (cfgRet == 0 && cfgReply == 0);

            uint32_t devArg = inDevMask;
            reply = -1;
            replySize = sizeof(reply);
            devRet = (*sess.handle)->command(sess.handle, EFFECT_CMD_SET_INPUT_DEVICE,
                                             sizeof(devArg), &devArg, &replySize, &reply);
            devReply = reply;

            struct __attribute__((packed)) ZnrFileParamCmd {
                int32_t status;
                uint32_t psize;
                uint32_t vsize;
                int32_t paramId;
                const char *frontPath;
                uint64_t reserved;
                const char *backPath;
            } fileCmd = {0, 4, 24, 0, sess.primaryTable.c_str(), 0, sess.backTable.c_str()};

            reply = -1;
            replySize = sizeof(reply);
            paramFileRet = (*sess.handle)->command(sess.handle, EFFECT_CMD_SET_PARAM,
                                                   sizeof(fileCmd), &fileCmd, &replySize, &reply);
            paramFileReply = reply;

            struct __attribute__((packed)) ZnrModeParamCmd {
                int32_t status;
                uint32_t psize;
                uint32_t vsize;
                int32_t paramId;
                int32_t modeIdx;
                uint8_t pad[20];
            } modeCmd = {0, 4, 4, 1, 0, {}};

            reply = -1;
            replySize = sizeof(reply);
            paramModeRet = (*sess.handle)->command(sess.handle, EFFECT_CMD_SET_PARAM,
                                                   sizeof(modeCmd), &modeCmd, &replySize, &reply);
            paramModeReply = reply;

            reply = -1;
            replySize = sizeof(reply);
            enRet = (*sess.handle)->command(sess.handle, EFFECT_CMD_ENABLE, 0, nullptr,
                                            &replySize, &reply);
            enReply = reply;
            sess.enabled = (enRet == 0 && enReply == 0);
        } else {
            ALOGE("%s: EffectCreate that bai ret=%d handle=%p", __func__, createRet, sess.handle);
            sess.handle = nullptr;
        }
    }

    auto it = std::find_if(g_sessions.begin(), g_sessions.end(),
                           [s](const ZnrSession &cur) { return cur.stream == s; });
    if (it == g_sessions.end()) {
        g_sessions.push_back(std::move(sess));
    } else {
        *it = std::move(sess);
    }

    ALOGI("%s: mode=%d dev=%d devMask=0x%x camera=%d sr=%u ch=%u bw=%u type=%d actuator=\"%s\" "
          "primary=%s back=%s create=%d SET_CONFIG ret=%d reply=%d SET_PARAM file ret=%d reply=%d "
          "SET_DEVICE ret=%d reply=%d SET_PARAM mode ret=%d reply=%d ENABLE ret=%d reply=%d",
          __func__, mode, devId, inDevMask, g_sessions.back().cameraOn ? 1 : 0,
          sr, ch, bw, a.type, actBuf,
          g_sessions.back().primaryTable.c_str(), g_sessions.back().backTable.c_str(),
          createRet, cfgRet, cfgReply, paramFileRet, paramFileReply,
          devRet, devReply, paramModeRet, paramModeReply, enRet, enReply);
}

void sony_znr_process(Stream *s, void *buf, int32_t size) {
    if (!s || !buf || size <= 0) return;

    int mode = property_get_int32(kPropMode, 0);
    if (mode < 1) return;

    std::lock_guard<std::mutex> lock(g_lock);
    auto it = std::find_if(g_sessions.begin(), g_sessions.end(),
                           [s](const ZnrSession &cur) { return cur.stream == s; });
    if (it == g_sessions.end()) return;

    ZnrSession &sess = *it;
    if (!sess.handle || !(*sess.handle)->process || !sess.pcm16 || !sess.enabled) return;
    if (sess.bitWidth != 16 || sess.channels != 2) return;
    if (sess.sampleRate != 44100 && sess.sampleRate != 48000) return;

    if ((size % 4) != 0) {
        if (!sess.loggedOddSize) {
            sess.loggedOddSize = true;
            ALOGW("%s: bo qua buffer le size=%d", __func__, size);
        }
        return;
    }

    const size_t frames = static_cast<size_t>(size) / 4;
    const size_t samples = static_cast<size_t>(size) / 2;
    sess.scratch.resize(samples);

    audio_buffer_t inBuf = {frames, {buf}};
    audio_buffer_t outBuf = {frames, {sess.scratch.data()}};
    int ret = (*sess.handle)->process(sess.handle, &inBuf, &outBuf);

    // Znr_process tra 1 khi ZNR dang bat va da xu ly; loi tra so am (-EINVAL)
    const bool procOk = (ret >= 0);

    if (procOk && znr_should_apply(sess, mode)) {
        if (sess.blkLogged < 5 || (sess.applyCount % 500) == 0) {
            log_block_stats(static_cast<const int16_t *>(buf), sess.scratch.data(), frames,
                            sess.devId);
            ++sess.blkLogged;
        }
        std::memcpy(buf, sess.scratch.data(), frames * 4);
        ++sess.applyCount;
        if (!sess.loggedApply) {
            sess.loggedApply = true;
            ALOGI("%s: apply first frames=%zu dev=%d mode=%d", __func__, frames, sess.devId, mode);
        } else if ((sess.applyCount % 500) == 0) {
            ALOGI("%s: apply count=%" PRIu64 " dev=%d", __func__, sess.applyCount, sess.devId);
        }
    }

    ++sess.procCount;
    if (!sess.loggedFirst) {
        sess.loggedFirst = true;
        ALOGI("%s: process first frames=%zu ret=%d stream=%p", __func__, frames, ret, s);
    } else if ((sess.procCount % 500) == 0) {
        ALOGI("%s: process count=%" PRIu64 " ret=%d stream=%p", __func__, sess.procCount, ret, s);
    }

    if (!procOk && ret != -ENODATA) {
        ++sess.errCount;
        if (sess.errCount <= 3 || (sess.errCount % 500) == 0) {
            ALOGW("%s: process loi ret=%d count=%" PRIu64, __func__, ret, sess.errCount);
        }
    }
}

void sony_znr_stream_close(Stream *s) {
    if (!s) return;
    std::lock_guard<std::mutex> lock(g_lock);
    auto it = std::find_if(g_sessions.begin(), g_sessions.end(),
                           [s](const ZnrSession &cur) { return cur.stream == s; });
    if (it == g_sessions.end()) return;

    if (it->handle) {
        if (it->enabled && (*it->handle)->command) {
            int32_t reply = 0;
            uint32_t replySize = sizeof(reply);
            (*it->handle)->command(it->handle, EFFECT_CMD_DISABLE, 0, nullptr, &replySize, &reply);
        }
        if (g_lib.releaseFn) {
            g_lib.releaseFn(it->handle);
        }
        it->handle = nullptr;
    }
    ALOGI("%s: stream=%p procCount=%" PRIu64 " applyCount=%" PRIu64,
          __func__, s, it->procCount, it->applyCount);
    g_sessions.erase(it);
}

void sony_znr_stream_in_start(Stream *s) {
    if (!s) return;
    /* 1VII: effect ZNR chi duoc tao o stream_in_start, khong tao som o open */
    int mode = property_get_int32(kPropMode, 0);
    if (mode < 1) return;

    bool need_create = false;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        auto it = std::find_if(g_sessions.begin(), g_sessions.end(),
                               [s](const ZnrSession &cur) { return cur.stream == s; });
        need_create = (it == g_sessions.end()) || (!it->handle);
    }
    if (need_create) {
        /* open lai se tao effect + SET_CONFIG/SET_DEVICE/SET_PARAM/ENABLE */
        sony_znr_stream_open(s);
    }
}

int sony_znr_update_devices(Stream *s) {
    if (!s) return -EINVAL;

    struct pal_stream_attributes a = {};
    if (s->getStreamAttributes(&a) != 0 || a.direction != PAL_AUDIO_INPUT) return -EINVAL;

    int devId = -1;
    std::vector<std::shared_ptr<Device>> devs;
    if (s->getPalDevices(devs) == 0) {
        for (const auto &dev : devs) {
            if (!dev) continue;
            struct pal_device dattr = {};
            if (dev->getDeviceAttributes(&dattr, s) != 0) continue;
            if (dattr.id == PAL_DEVICE_IN_SPEAKER_MIC) {
                devId = dattr.id;
                break;
            }
            if (devId < 0 || dattr.id == PAL_DEVICE_IN_HANDSET_MIC) {
                devId = dattr.id;
            }
        }
    }
    if (devId < 0) return -EINVAL;

    const uint32_t newMask = (devId == PAL_DEVICE_IN_SPEAKER_MIC) ? 0x80000080u : 0x80000004u;

    bool devChanged = false;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        auto it = std::find_if(g_sessions.begin(), g_sessions.end(),
                               [s](const ZnrSession &cur) { return cur.stream == s; });
        if (it == g_sessions.end()) return -EINVAL;
        if (it->devId != devId || it->deviceMask != newMask) {
            it->devId = devId;
            it->deviceMask = newMask;
            devChanged = true;
            ALOGI("%s: doi thiet bi dev=%d mask=0x%x", __func__, devId, newMask);
        }
    }

    /* Doi thiet bi thi phai SET_DEVICE lai cho effect, open lai la gon nhat */
    if (devChanged) sony_znr_stream_open(s);
    return 0;
}

void sony_znr_stream_read_begin(Stream *s) {
    if (!s) return;
    /* 1VII: dau moi chu ky doc kiem tra lai thiet bi (rut/cam mic, doi route) */
    int mode = property_get_int32(kPropMode, 0);
    if (mode < 1) return;
    sony_znr_update_devices(s);
}

#endif /* SONYDSEE_EXT */
