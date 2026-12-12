/*
 * Fade-In cho QTI PAL theo cau truc 1VII.
 *
 * Blob 1VII thuc hien fade thong qua payload effect (Session::setEffectParameters).
 * O day PAL source da co duong set effect, nhung de khong phu thuoc firmware
 * MSPP/DAP ta lam tuong duong bang cach ramp bien do buffer PCM ngay tai
 * StreamPCM::write, giu nguyen tap property/log cua 1VII de doi chieu runtime.
 */

#define LOG_TAG "SonyFadeIn"

#include "SonyFadeInExt.h"

#ifdef SONYFADEIN_EXT

#include <cutils/properties.h>
#include <log/log.h>
#include <mutex>
#include <string.h>
#include <time.h>

#include "PalDefs.h"

namespace {

/* Mode am thanh Android (khop fade_in_set_mode cua blob) */
constexpr int kModeNormal = 0;
constexpr int kModeRingtone = 1;
constexpr int kModeInCall = 2;
constexpr int kModeInCallScreen = 3;

/* Thoi gian ramp (us) theo tung nguon phat */
constexpr int64_t kRampUsNormal = 20000;   /* 20 ms */
constexpr int64_t kRampUsRingtone = 60000; /* 60 ms */
constexpr int64_t kRampUsCall = 120000;    /* 120 ms */

/* So khung toi thieu de con dang lam fade */
constexpr size_t kMinFrames = 32;

struct FadeInState {
    bool initialized = false;
    bool data_allocated = false;
    int new_mode = kModeNormal;
    int old_mode = kModeNormal;
    bool is_mode_call = false;
    bool is_call = false;
    bool is_after_endcall = false;
    bool is_speakerphone = false;
    bool is_speaker_started = false;
    bool is_fade_in_ok = false;
    bool force_fade = false;
    bool fade_available = false;
    int64_t mode_change_us = 0;
    int64_t call_start_us = 0;
    int64_t call_end_us = 0;
    /* Tien trinh ramp tren mot stream */
    uint32_t active_channels = 0;
    uint32_t active_rate = 48000;
    size_t ramp_total_frames = 0;
    size_t ramp_done_frames = 0;
};

std::mutex g_lock;
FadeInState g_state;

int64_t now_us() {
    struct timespec ts = {};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return static_cast<int64_t>(ts.tv_sec) * 1000000 + ts.tv_nsec / 1000;
}

bool is_call_mode(int mode) {
    return mode == kModeInCall || mode == kModeInCallScreen;
}

/* Thoi gian ramp theo mode hien tai */
int64_t ramp_duration_us_locked() {
    if (g_state.force_fade) return kRampUsRingtone;
    if (g_state.is_mode_call || g_state.is_call) return kRampUsCall;
    if (g_state.new_mode == kModeRingtone) return kRampUsRingtone;
    return kRampUsNormal;
}

void reset_ramp_locked(uint32_t channels, uint32_t sample_rate, int64_t ramp_us) {
    if (sample_rate == 0) sample_rate = 48000;
    size_t frames = static_cast<size_t>(ramp_us * sample_rate / 1000000);
    if (frames < kMinFrames) frames = kMinFrames;
    g_state.active_channels = channels;
    g_state.active_rate = sample_rate;
    g_state.ramp_total_frames = frames;
    g_state.ramp_done_frames = 0;
}

}  // namespace

void sony_fade_in_init(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (g_state.initialized) return;
    memset(&g_state, 0, sizeof(g_state));
    g_state.initialized = true;
    g_state.data_allocated = true;
    g_state.force_fade = property_get_bool("vendor.audio.fade_in.force", false);
    ALOGI("fade_in_init: initialized (force=%d)", g_state.force_fade ? 1 : 0);
}

void sony_fade_in_deinit(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (!g_state.initialized) return;
    ALOGI("fade_in_deinit: bye");
    g_state.data_allocated = false;
    g_state.initialized = false;
}

void sony_fade_in_set_mode(int new_mode, int is_call) {
    std::lock_guard<std::mutex> lock(g_lock);
    int old_mode = g_state.new_mode;
    g_state.old_mode = old_mode;
    g_state.new_mode = new_mode;
    g_state.is_mode_call = (is_call != 0);
    g_state.mode_change_us = now_us();

    if (is_call_mode(new_mode) && !is_call_mode(old_mode)) {
        g_state.call_start_us = g_state.mode_change_us;
        g_state.is_call = true;
        ALOGI("fade_in_set_mode: Start call: timeUs=%lld",
              static_cast<long long>(g_state.call_start_us));
    } else if (!is_call_mode(new_mode) && is_call_mode(old_mode)) {
        g_state.call_end_us = g_state.mode_change_us;
        g_state.is_call = false;
        g_state.is_after_endcall = true;
        ALOGI("fade_in_set_mode: End call: timeUs=%lld",
              static_cast<long long>(g_state.call_end_us));
    }
    if (new_mode == kModeRingtone) {
        ALOGI("fade_in_set_mode: Ringtone: timeUs=%lld",
              static_cast<long long>(g_state.mode_change_us));
    }
    ALOGI("fade_in_set_mode: new-mode=%d, old-mode=%d, is_call=%d, is_mode_call=%d",
          new_mode, old_mode, g_state.is_call ? 1 : 0,
          is_call_mode(new_mode) ? 1 : 0);

    /* Mode doi thi huy ramp dang chay de lan phat sau ramp lai tu dau */
    g_state.ramp_total_frames = 0;
    g_state.ramp_done_frames = 0;
    g_state.fade_available = false;
}

void sony_fade_in_device_start(pal_device_id_t dev_id) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (dev_id == PAL_DEVICE_OUT_SPEAKER) {
        g_state.is_speaker_started = true;
        g_state.is_speakerphone = true;
        ALOGI("fade_in_device_start: Speaker device is started");
        ALOGI("fade_in_device_start: Start speakerphone");
    }
    if (g_state.force_fade && !g_state.is_fade_in_ok) {
        g_state.is_fade_in_ok = true;
        ALOGI("fade_in_device_start: Forcely turn fade-in on !!");
    }
    /* Fade chi hop le khi mode la call, vua ket thuc cuoc goi, hoac bi ep */
    bool available = g_state.is_mode_call || g_state.is_after_endcall ||
                     g_state.force_fade;
    ALOGI("fade_in_device_start: is_fade_in_ok=%d (is_mode_call=%d, is_after_endcall=%d)",
          available ? 1 : 0, g_state.is_mode_call ? 1 : 0,
          g_state.is_after_endcall ? 1 : 0);
    if (!available) return;
    g_state.fade_available = true;
    g_state.ramp_total_frames = 0;
    g_state.ramp_done_frames = 0;
}

void sony_fade_in_device_stop(pal_device_id_t dev_id) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (dev_id == PAL_DEVICE_OUT_SPEAKER) {
        g_state.is_speaker_started = false;
        g_state.is_speakerphone = false;
        ALOGI("fade_in_device_stop: Speaker device is stopped");
        ALOGI("fade_in_device_stop: End speakerphone");
    }
    g_state.ramp_total_frames = 0;
    g_state.ramp_done_frames = 0;
    g_state.is_after_endcall = false;
}

size_t sony_fade_in_process(void *buf, size_t bytes, uint32_t channels,
                            uint32_t sample_rate, uint32_t bit_width) {
    if (!buf || bytes == 0 || channels == 0) return 0;
    /* Chi ho tro PCM 16-bit; dinh dang khac thi khong dung vao buffer */
    if (bit_width != 16) return 0;

    std::lock_guard<std::mutex> lock(g_lock);
    if (!g_state.initialized || !g_state.fade_available) return 0;

    int64_t ramp_us = ramp_duration_us_locked();
    if (ramp_us <= 0) return 0;

    if (g_state.ramp_total_frames == 0 || g_state.active_channels != channels ||
        g_state.active_rate != sample_rate) {
        reset_ramp_locked(channels, sample_rate, ramp_us);
    }
    if (g_state.ramp_done_frames >= g_state.ramp_total_frames) return 0;

    size_t frame_bytes = sizeof(int16_t) * channels;
    size_t frames = bytes / frame_bytes;
    if (frames == 0) return 0;

    size_t remaining = g_state.ramp_total_frames - g_state.ramp_done_frames;
    size_t apply = frames < remaining ? frames : remaining;

    int16_t *pcm = static_cast<int16_t *>(buf);
    int32_t ch_l_min = 0;
    int32_t ch_r_max = 0;

    for (size_t i = 0; i < apply; ++i) {
        /* He so 0..1 tang dan tren toan bo chu ky ramp */
        double done = static_cast<double>(g_state.ramp_done_frames + i + 1);
        double factor = done / static_cast<double>(g_state.ramp_total_frames);
        for (uint32_t c = 0; c < channels; ++c) {
            int32_t v = static_cast<int32_t>(pcm[i * channels + c] * factor);
            if (v > 32767) v = 32767;
            if (v < -32768) v = -32768;
            pcm[i * channels + c] = static_cast<int16_t>(v);
        }
        int32_t l = pcm[i * channels];
        int32_t r = (channels > 1) ? pcm[i * channels + 1] : l;
        if (l < ch_l_min) ch_l_min = l;
        if (r > ch_r_max) ch_r_max = r;
    }

    g_state.ramp_done_frames += apply;

    ALOGV("fade_in_execute_if_needed: Fade-In Executed !! ret=%d (ch_l=%d, ch_r=%d)",
          static_cast<int>(apply), ch_l_min, ch_r_max);
    return apply * frame_bytes;
}

#endif /* SONYFADEIN_EXT */
