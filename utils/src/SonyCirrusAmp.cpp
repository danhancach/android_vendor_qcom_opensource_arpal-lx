/*
 * Nap firmware DSP1 va ap dung hieu chuan nha may (TA 5V) cho amp loa Cirrus CS35L45.
 * Chi doc TA (miscta_get_unit_size / miscta_read_unit), tuyet doi khong ghi de TA.
 * Trinh tu 5V: Boot=0 -> Preload=0 -> Firmware=Protection -> DACPCM=DSP_TX1
 *   -> Preload=1 -> ghi CAL_R/CAL_STATUS/CAL_CHECKSUM -> Boot=1 -> silence -> verify.
 */

#define LOG_TAG "PAL: SonyCirrusAmp"

#ifdef SONYCIRRUS_AMP_EXT

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <cutils/properties.h>
#include <cutils/str_parms.h>
#include <log/log.h>
#include <tinyalsa/asoundlib.h>

#include "PalApi.h"
#include "PalDefs.h"
#include "SonyCirrusAmp.h"

#define AMP_CTL_BUF          64
#define AMP_SET_RETRY        10
#define AMP_OPEN_RETRY       30
#define AMP_OPEN_DELAY_US    100000
#define AMP_FW_WAIT_US       500000
#define AMP_SILENCE_BUF_SZ   16384
#define AMP_CAL_BYTES        4

/* Danh sach unit TA 5V (pdx237) dung de doc hieu chuan CS35L45 */
#define TA_UNIT_STATUS       4700
#define TA_UNIT_TIME         4701
#define TA_UNIT_AMBIENT      4702

#define TA_UNIT_L_CAL_R      4703
#define TA_UNIT_L_CAL_STATUS 4704
#define TA_UNIT_L_CAL_CSUM   4705
#define TA_UNIT_L_DIAG_F0    4706
#define TA_UNIT_L_DIAG_ZDIFF 4707
#define TA_UNIT_L_DIAG_STAT  4708

#define TA_UNIT_R_CAL_R      4709
#define TA_UNIT_R_CAL_STATUS 4710
#define TA_UNIT_R_CAL_CSUM   4711
#define TA_UNIT_R_DIAG_F0    4712
#define TA_UNIT_R_DIAG_ZDIFF 4713
#define TA_UNIT_R_DIAG_STAT  4714

#define MISCTA_LIB_PATH      "/vendor/lib64/libmiscta.so"

typedef int (*miscta_get_unit_size_fn)(uint32_t id, uint32_t *size);
typedef int (*miscta_read_unit_fn)(uint32_t id, void *buf, uint32_t *size);

struct cirrus_ch_cal {
    uint8_t cal_r[AMP_CAL_BYTES];
    uint8_t cal_status[AMP_CAL_BYTES];
    uint8_t cal_checksum[AMP_CAL_BYTES];
    uint8_t diag_f0[AMP_CAL_BYTES];
    uint8_t diag_z_low_diff[AMP_CAL_BYTES];
    uint8_t diag_f0_status[AMP_CAL_BYTES];
    bool has_cal;
};

struct cirrus_state {
    bool enabled;
    bool initialized;
    bool thread_started;
    int card;
    int action_state;
    pthread_t thread;
    pthread_mutex_t lock;

    uint8_t ta_status;
    int64_t ta_time;
    uint8_t ambient[AMP_CAL_BYTES];
    struct cirrus_ch_cal ch_l;
    struct cirrus_ch_cal ch_r;
};

static struct cirrus_state g_cirrus = {
    .enabled = false,
    .initialized = false,
    .thread_started = false,
    .card = 0,
    .action_state = 0,
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .ta_status = 0,
    .ta_time = 0,
    .ambient = { 0x00, 0x00, 0x00, 0x17 },
};

static const uint8_t k_cal_set_done[AMP_CAL_BYTES] = { 0x00, 0x00, 0x00, 0x02 };
static const uint8_t k_cspl_state_ok[AMP_CAL_BYTES] = { 0x00, 0x00, 0x00, 0x00 };

static bool is_all_ff(const uint8_t b[AMP_CAL_BYTES])
{
    return b[0] == 0xFF && b[1] == 0xFF && b[2] == 0xFF && b[3] == 0xFF;
}

static void reset_ch_cal(struct cirrus_ch_cal *c)
{
    memset(c->cal_r, 0xFF, AMP_CAL_BYTES);
    memset(c->cal_status, 0xFF, AMP_CAL_BYTES);
    memset(c->cal_checksum, 0xFF, AMP_CAL_BYTES);
    memset(c->diag_f0, 0xFF, AMP_CAL_BYTES);
    memset(c->diag_z_low_diff, 0xFF, AMP_CAL_BYTES);
    memset(c->diag_f0_status, 0xFF, AMP_CAL_BYTES);
    c->has_cal = false;
}

/* Tao ten control co tien to kenh L/R */
static void amp_ctl_name(const char *base, const char *ch, char *out, size_t sz)
{
    if (!ch || ch[0] == '\0')
        snprintf(out, sz, "%s", base);
    else
        snprintf(out, sz, "%s %s", ch, base);
}

static int amp_get_bool(struct mixer *m, const char *ch, const char *base)
{
    char name[AMP_CTL_BUF];
    amp_ctl_name(base, ch, name, sizeof(name));
    struct mixer_ctl *ctl = mixer_get_ctl_by_name(m, name);
    if (!ctl) {
        ALOGE("thieu control '%s'", name);
        return -ENOENT;
    }
    return mixer_ctl_get_value(ctl, 0);
}

static int amp_set_bool(struct mixer *m, const char *ch, const char *base, int val)
{
    char name[AMP_CTL_BUF];
    amp_ctl_name(base, ch, name, sizeof(name));
    struct mixer_ctl *ctl = mixer_get_ctl_by_name(m, name);
    if (!ctl) {
        ALOGE("thieu control '%s'", name);
        return -ENOENT;
    }
    return mixer_ctl_set_value(ctl, 0, val);
}

static int amp_set_enum(struct mixer *m, const char *ch, const char *base, const char *val)
{
    char name[AMP_CTL_BUF];
    amp_ctl_name(base, ch, name, sizeof(name));
    struct mixer_ctl *ctl = mixer_get_ctl_by_name(m, name);
    if (!ctl) {
        ALOGE("thieu enum control '%s'", name);
        return -ENOENT;
    }
    return mixer_ctl_set_enum_by_string(ctl, val);
}

static int amp_get_array(struct mixer *m, const char *ch, const char *base, uint8_t out[AMP_CAL_BYTES])
{
    char name[AMP_CTL_BUF];
    amp_ctl_name(base, ch, name, sizeof(name));
    struct mixer_ctl *ctl = mixer_get_ctl_by_name(m, name);
    if (!ctl) {
        ALOGE("thieu array control '%s'", name);
        return -ENOENT;
    }
    return mixer_ctl_get_array(ctl, out, AMP_CAL_BYTES);
}

static int amp_set_array(struct mixer *m, const char *ch, const char *base, const uint8_t in[AMP_CAL_BYTES])
{
    char name[AMP_CTL_BUF];
    amp_ctl_name(base, ch, name, sizeof(name));
    struct mixer_ctl *ctl = mixer_get_ctl_by_name(m, name);
    if (!ctl) {
        ALOGE("thieu array control '%s'", name);
        return -ENOENT;
    }
    return mixer_ctl_set_array(ctl, in, AMP_CAL_BYTES);
}

static int amp_wait(struct mixer *m, const char *ch, const char *base, int target, int retries)
{
    for (int i = 0; i < retries; i++) {
        if (amp_get_bool(m, ch, base) == target)
            return 0;
        usleep(10000);
    }
    return -ETIMEDOUT;
}

static struct mixer *amp_open_mixer(int card, int retries)
{
    struct mixer *m = NULL;
    for (int i = 0; i < retries; i++) {
        m = mixer_open(card);
        if (m)
            return m;
        usleep(AMP_OPEN_DELAY_US);
    }
    return NULL;
}

/* Mo mixer handle moi de thay control dong do wm_adsp tao sau khi preload fw */
static struct mixer *amp_open_mixer_with_ctl(int card, const char *ch,
                                             const char *base, int retries)
{
    char name[AMP_CTL_BUF];
    amp_ctl_name(base, ch, name, sizeof(name));

    for (int i = 0; i < retries; i++) {
        struct mixer *m = mixer_open(card);
        if (m) {
            if (mixer_get_ctl_by_name(m, name))
                return m;
            mixer_close(m);
        }
        usleep(AMP_OPEN_DELAY_US);
    }
    ALOGW("het retry khong thay control '%s', fallback mo mixer thuong", name);
    return amp_open_mixer(card, 3);
}

/* Doc 1 unit TA 4 byte va dao nguoc thu tu byte (LE TA -> BE DSP1 CS35L45) */
static int read_ta_be4(miscta_get_unit_size_fn get_sz, miscta_read_unit_fn read_u,
                       uint32_t id, uint8_t dst[AMP_CAL_BYTES])
{
    uint32_t sz = 0;
    int ret = get_sz(id, &sz);
    if (ret != 0 || sz == 0 || sz > AMP_CAL_BYTES) {
        ALOGW("miscta_get_unit_size: id=%u error=%d sz=%u", id, ret, sz);
        return -EINVAL;
    }

    uint8_t raw[AMP_CAL_BYTES] = { 0 };
    ret = read_u(id, raw, &sz);
    if (ret != 0 || sz == 0 || sz > AMP_CAL_BYTES) {
        ALOGW("miscta_read_unit: id=%u ret=%d sz=%u", id, ret, sz);
        return -EIO;
    }

    /* Chuyen LE -> BE giong lenh rev64 trong libar-pal stock 5V */
    memset(dst, 0, AMP_CAL_BYTES);
    for (uint32_t i = 0; i < sz; i++) {
        dst[AMP_CAL_BYTES - sz + i] = raw[sz - 1 - i];
    }

    ALOGI("miscta_read_unit: id=%u val=%02x %02x %02x %02x",
          id, dst[0], dst[1], dst[2], dst[3]);
    return 0;
}

static void load_ta_calibration(void)
{
    void *handle = dlopen(MISCTA_LIB_PATH, RTLD_LAZY);
    if (!handle) {
        ALOGW("khong mo duoc %s: %s (dung mac dinh Protection)", MISCTA_LIB_PATH, dlerror());
        return;
    }

    miscta_get_unit_size_fn get_sz =
        reinterpret_cast<miscta_get_unit_size_fn>(dlsym(handle, "miscta_get_unit_size"));
    miscta_read_unit_fn read_u =
        reinterpret_cast<miscta_read_unit_fn>(dlsym(handle, "miscta_read_unit"));
    if (!get_sz || !read_u) {
        ALOGW("thieu symbol miscta_get_unit_size/miscta_read_unit");
        dlclose(handle);
        return;
    }

    /* Doc trang thai va thoi gian hieu chuan */
    uint32_t sz = 0;
    if (get_sz(TA_UNIT_STATUS, &sz) == 0 && sz == 1) {
        uint8_t st = 0;
        if (read_u(TA_UNIT_STATUS, &st, &sz) == 0) {
            g_cirrus.ta_status = st;
            ALOGI("miscta_read_unit: id=%u val=%u", TA_UNIT_STATUS, st);
        }
    }
    sz = 0;
    if (get_sz(TA_UNIT_TIME, &sz) == 0 && sz == sizeof(int64_t)) {
        int64_t ts = 0;
        if (read_u(TA_UNIT_TIME, &ts, &sz) == 0) {
            g_cirrus.ta_time = ts;
            ALOGI("miscta_read_unit: id=%u val=%lld", TA_UNIT_TIME, (long long)ts);
        }
    }

    uint8_t amb[AMP_CAL_BYTES];
    if (read_ta_be4(get_sz, read_u, TA_UNIT_AMBIENT, amb) == 0 && !is_all_ff(amb))
        memcpy(g_cirrus.ambient, amb, AMP_CAL_BYTES);

    /* Doc hieu chuan kenh L (4703..4708) */
    read_ta_be4(get_sz, read_u, TA_UNIT_L_CAL_R, g_cirrus.ch_l.cal_r);
    read_ta_be4(get_sz, read_u, TA_UNIT_L_CAL_STATUS, g_cirrus.ch_l.cal_status);
    read_ta_be4(get_sz, read_u, TA_UNIT_L_CAL_CSUM, g_cirrus.ch_l.cal_checksum);
    read_ta_be4(get_sz, read_u, TA_UNIT_L_DIAG_F0, g_cirrus.ch_l.diag_f0);
    read_ta_be4(get_sz, read_u, TA_UNIT_L_DIAG_ZDIFF, g_cirrus.ch_l.diag_z_low_diff);
    read_ta_be4(get_sz, read_u, TA_UNIT_L_DIAG_STAT, g_cirrus.ch_l.diag_f0_status);

    g_cirrus.ch_l.has_cal = !is_all_ff(g_cirrus.ch_l.cal_r) &&
                            !is_all_ff(g_cirrus.ch_l.cal_status) &&
                            !is_all_ff(g_cirrus.ch_l.cal_checksum);

    /* Doc hieu chuan kenh R (4709..4714) */
    read_ta_be4(get_sz, read_u, TA_UNIT_R_CAL_R, g_cirrus.ch_r.cal_r);
    read_ta_be4(get_sz, read_u, TA_UNIT_R_CAL_STATUS, g_cirrus.ch_r.cal_status);
    read_ta_be4(get_sz, read_u, TA_UNIT_R_CAL_CSUM, g_cirrus.ch_r.cal_checksum);
    read_ta_be4(get_sz, read_u, TA_UNIT_R_DIAG_F0, g_cirrus.ch_r.diag_f0);
    read_ta_be4(get_sz, read_u, TA_UNIT_R_DIAG_ZDIFF, g_cirrus.ch_r.diag_z_low_diff);
    read_ta_be4(get_sz, read_u, TA_UNIT_R_DIAG_STAT, g_cirrus.ch_r.diag_f0_status);

    g_cirrus.ch_r.has_cal = !is_all_ff(g_cirrus.ch_r.cal_r) &&
                            !is_all_ff(g_cirrus.ch_r.cal_status) &&
                            !is_all_ff(g_cirrus.ch_r.cal_checksum);

    ALOGI("TA calib loaded: has_cal L=%d R=%d ambient=%02x %02x %02x %02x",
          g_cirrus.ch_l.has_cal, g_cirrus.ch_r.has_cal,
          g_cirrus.ambient[0], g_cirrus.ambient[1],
          g_cirrus.ambient[2], g_cirrus.ambient[3]);

    dlclose(handle);
}

static bool amp_channel_calib_already_applied(struct mixer *m, const char *ch,
                                              const struct cirrus_ch_cal *cal)
{
    if (amp_get_bool(m, ch, "DSP1 Preload Switch") != 1 ||
        amp_get_bool(m, ch, "DSP1 Boot Switch") != 1)
        return false;

    if (!cal->has_cal)
        return true;

    uint8_t set_stat[AMP_CAL_BYTES] = { 0 };
    uint8_t r_sel[AMP_CAL_BYTES] = { 0 };
    uint8_t cspl_st[AMP_CAL_BYTES] = { 0 };

    if (amp_get_array(m, ch, "DSP1 Protection cd CAL_SET_STATUS", set_stat) < 0 ||
        amp_get_array(m, ch, "DSP1 Protection cd CAL_R_SELECTED", r_sel) < 0 ||
        amp_get_array(m, ch, "DSP1 Protection cd CSPL_STATE", cspl_st) < 0)
        return false;

    return memcmp(set_stat, k_cal_set_done, AMP_CAL_BYTES) == 0 &&
           memcmp(cspl_st, k_cspl_state_ok, AMP_CAL_BYTES) == 0 &&
           memcmp(r_sel, cal->cal_r, AMP_CAL_BYTES) == 0;
}

static int cirrus_exec_fw_download_ch(int card, const char *ch,
                                      const struct cirrus_ch_cal *cal)
{
    struct mixer *m = amp_open_mixer(card, 5);
    if (!m) {
        ALOGE("[%s] khong mo duoc mixer card %d (errno %d)", ch, card, errno);
        return -ENODEV;
    }

    int ret = 0;
    /* Chi ha Boot Switch khi Preload va Boot dang cung bat de tranh loi kernel */
    if (amp_get_bool(m, ch, "DSP1 Preload Switch") == 1 &&
        amp_get_bool(m, ch, "DSP1 Boot Switch") == 1) {
        amp_set_bool(m, ch, "DSP1 Boot Switch", 0);
        amp_wait(m, ch, "DSP1 Boot Switch", 0, AMP_SET_RETRY);
    }

    if (amp_get_bool(m, ch, "DSP1 Preload Switch") != 0) {
        ret = amp_set_bool(m, ch, "DSP1 Preload Switch", 0);
        if (ret < 0) {
            mixer_close(m);
            return ret;
        }
        amp_wait(m, ch, "DSP1 Preload Switch", 0, AMP_SET_RETRY);
        usleep(10000);
    }

    ret = amp_set_enum(m, ch, "DSP1 Firmware", "Protection");
    if (ret < 0) {
        mixer_close(m);
        return ret;
    }

    ret = amp_set_enum(m, ch, "DACPCM Source", "DSP_TX1");
    if (ret < 0) {
        mixer_close(m);
        return ret;
    }

    ret = amp_set_bool(m, ch, "DSP1 Preload Switch", 1);
    if (ret < 0) {
        mixer_close(m);
        return ret;
    }
    ret = amp_wait(m, ch, "DSP1 Preload Switch", 1, AMP_SET_RETRY);
    mixer_close(m);
    if (ret < 0)
        return ret;

    /* Cho wm_adsp nap xong .wmfw/.bin va tao control dong giong stock 5V */
    usleep(AMP_FW_WAIT_US);

    m = amp_open_mixer_with_ctl(card, ch, "DSP1 Protection cd CAL_R", 10);
    if (!m) {
        ALOGE("[%s] khong mo lai duoc mixer sau preload", ch);
        return -ENODEV;
    }

    /* Ghi thong so hieu chuan TA truoc khi bat Boot Switch */
    if (cal->has_cal) {
        if (amp_set_array(m, ch, "DSP1 Protection cd CAL_R", cal->cal_r) < 0 ||
            amp_set_array(m, ch, "DSP1 Protection cd CAL_STATUS", cal->cal_status) < 0 ||
            amp_set_array(m, ch, "DSP1 Protection cd CAL_CHECKSUM", cal->cal_checksum) < 0) {
            ALOGW("[%s] khong ghi duoc day du control CAL_*, tiep tuc boot mac dinh", ch);
        }
    }

    ret = amp_set_bool(m, ch, "DSP1 Boot Switch", 1);
    if (ret < 0) {
        mixer_close(m);
        return ret;
    }
    ret = amp_wait(m, ch, "DSP1 Boot Switch", 1, AMP_SET_RETRY);
    if (ret < 0) {
        mixer_close(m);
        return ret;
    }

    usleep(100000);

    uint8_t cspl_en[AMP_CAL_BYTES] = { 0 };
    amp_get_array(m, ch, "DSP1 Protection cd CSPL_ENABLE", cspl_en);
    ALOGI("[%s] FW download done, CSPL_ENABLE=%02x%02x%02x%02x has_cal=%d",
          ch, cspl_en[0], cspl_en[1], cspl_en[2], cspl_en[3], cal->has_cal);
    mixer_close(m);
    return 0;
}

/* Phat 1 buffer silence ngan qua sony-cirrus-speaker-calibration de DSP1 ap CAL_R */
static int cirrus_do_play_silence_ar(void)
{
    struct pal_stream_attributes attr;
    struct pal_device dev;
    struct pal_buffer buf;
    pal_stream_handle_t *stream = NULL;
    uint8_t *data = NULL;
    int ret = 0;

    memset(&attr, 0, sizeof(attr));
    attr.type = PAL_STREAM_LOW_LATENCY;
    attr.direction = PAL_AUDIO_OUTPUT;
    attr.out_media_config.sample_rate = 48000;
    attr.out_media_config.bit_width = 16;
    attr.out_media_config.aud_fmt_id = PAL_AUDIO_FMT_PCM_S16_LE;
    attr.out_media_config.ch_info.channels = 2;
    attr.out_media_config.ch_info.ch_map[0] = PAL_CHMAP_CHANNEL_FL;
    attr.out_media_config.ch_info.ch_map[1] = PAL_CHMAP_CHANNEL_FR;

    memset(&dev, 0, sizeof(dev));
    dev.id = PAL_DEVICE_OUT_SPEAKER;
    dev.config = attr.out_media_config;
    strlcpy(dev.custom_config.custom_key, "sony-cirrus-speaker-calibration",
            sizeof(dev.custom_config.custom_key));

    data = static_cast<uint8_t *>(calloc(AMP_SILENCE_BUF_SZ, 1));
    if (!data)
        return -ENOMEM;

    ret = pal_stream_open(&attr, 1, &dev, 0, NULL, NULL, 0, &stream);
    if (ret < 0 || !stream) {
        ALOGW("pal_stream_open(silence) that bai: %d", ret);
        free(data);
        return ret < 0 ? ret : -EINVAL;
    }

    ret = pal_stream_start(stream);
    if (ret < 0) {
        ALOGW("pal_stream_start(silence) that bai: %d", ret);
        goto close_exit;
    }

    memset(&buf, 0, sizeof(buf));
    buf.buffer = data;
    buf.size = AMP_SILENCE_BUF_SZ;
    ret = static_cast<int>(pal_stream_write(stream, &buf));
    if (ret < 0) {
        ALOGW("pal_stream_write(silence) that bai: %d", ret);
    } else {
        ALOGI("phat silence kich hoat DSP1 xong (%d bytes)", ret);
    }

    pal_stream_stop(stream);
close_exit:
    pal_stream_close(stream);
    free(data);
    return ret < 0 ? ret : 0;
}

static bool cirrus_calib_applied_check(struct mixer *m, const char *ch,
                                       const struct cirrus_ch_cal *cal)
{
    uint8_t set_stat[AMP_CAL_BYTES] = { 0 };
    uint8_t cal_r[AMP_CAL_BYTES] = { 0 };
    uint8_t r_sel[AMP_CAL_BYTES] = { 0 };
    uint8_t cspl_st[AMP_CAL_BYTES] = { 0 };

    amp_get_array(m, ch, "DSP1 Protection cd CAL_SET_STATUS", set_stat);
    amp_get_array(m, ch, "DSP1 Protection cd CAL_R", cal_r);
    amp_get_array(m, ch, "DSP1 Protection cd CAL_R_SELECTED", r_sel);
    amp_get_array(m, ch, "DSP1 Protection cd CSPL_STATE", cspl_st);

    ALOGI("[%s] CAL_SET_STATUS=%02x%02x%02x%02x CAL_R=%02x%02x%02x%02x "
          "CAL_R_SELECTED=%02x%02x%02x%02x CSPL_STATE=%02x%02x%02x%02x",
          ch,
          set_stat[0], set_stat[1], set_stat[2], set_stat[3],
          cal_r[0], cal_r[1], cal_r[2], cal_r[3],
          r_sel[0], r_sel[1], r_sel[2], r_sel[3],
          cspl_st[0], cspl_st[1], cspl_st[2], cspl_st[3]);

    if (!cal->has_cal)
        return true;

    bool ok = memcmp(set_stat, k_cal_set_done, AMP_CAL_BYTES) == 0 &&
              memcmp(cspl_st, k_cspl_state_ok, AMP_CAL_BYTES) == 0 &&
              memcmp(r_sel, cal->cal_r, AMP_CAL_BYTES) == 0;
    if (ok)
        ALOGI("[%s] Calibration applied success!!", ch);
    else
        ALOGW("[%s] Calibration applied failure!!", ch);
    return ok;
}

static int cirrus_check_error_state(void)
{
    struct mixer *m = amp_open_mixer(g_cirrus.card, 1);
    if (!m)
        return -ENODEV;

    uint8_t err_l[AMP_CAL_BYTES] = { 0 };
    uint8_t err_r[AMP_CAL_BYTES] = { 0 };
    int rc_l = amp_get_array(m, "L", "DSP1 Protection cd CSPL_ERRORNO", err_l);
    int rc_r = amp_get_array(m, "R", "DSP1 Protection cd CSPL_ERRORNO", err_r);
    mixer_close(m);

    if (rc_l < 0 || rc_r < 0)
        return -ENOENT;

    int val_l = err_l[3];
    int val_r = err_r[3];
    if (val_l != 0 || val_r != 0)
        ALOGE("cirrus_check_error_state: L=%d R=%d", val_l, val_r);
    return val_l != 0 ? val_l : val_r;
}

static void *cirrus_thread_func(void *arg)
{
    (void)arg;
    ALOGI("cirrus_thread_func +");

    /* Doc TA trong luong nen co retry phong truong hop tad dang ban o early boot */
    for (int i = 0; i < 5; i++) {
        load_ta_calibration();
        if (g_cirrus.ch_l.has_cal || g_cirrus.ch_r.has_cal)
            break;
        ALOGW("TA calib chua san sang (lan %d/5), thu lai sau 200ms", i + 1);
        usleep(200000);
    }

    struct mixer *m = amp_open_mixer(g_cirrus.card, AMP_OPEN_RETRY);
    if (!m) {
        ALOGE("khong mo duoc mixer card %d (errno %d)", g_cirrus.card, errno);
        pthread_mutex_lock(&g_cirrus.lock);
        g_cirrus.action_state = 0;
        pthread_mutex_unlock(&g_cirrus.lock);
        return NULL;
    }

    bool l_done = amp_channel_calib_already_applied(m, "L", &g_cirrus.ch_l);
    bool r_done = amp_channel_calib_already_applied(m, "R", &g_cirrus.ch_r);
    mixer_close(m);

    if (l_done && r_done) {
        ALOGI("DSP1 va calib da ap dung san cho ca L/R, bo qua nap lai");
        pthread_mutex_lock(&g_cirrus.lock);
        g_cirrus.action_state = 0;
        pthread_mutex_unlock(&g_cirrus.lock);
        return NULL;
    }

    if (cirrus_exec_fw_download_ch(g_cirrus.card, "L", &g_cirrus.ch_l) < 0)
        ALOGE("nap firmware kenh L that bai");
    if (cirrus_exec_fw_download_ch(g_cirrus.card, "R", &g_cirrus.ch_r) < 0)
        ALOGE("nap firmware kenh R that bai");

    if (g_cirrus.ch_l.has_cal || g_cirrus.ch_r.has_cal) {
        int sret = -1;
        for (int i = 0; i < 3; i++) {
            sret = cirrus_do_play_silence_ar();
            if (sret >= 0)
                break;
            ALOGW("phat silence that bai (%d, lan %d/3), thu lai sau 500ms", sret, i + 1);
            usleep(500000);
        }

        m = amp_open_mixer(g_cirrus.card, 5);
        if (m) {
            cirrus_calib_applied_check(m, "L", &g_cirrus.ch_l);
            cirrus_calib_applied_check(m, "R", &g_cirrus.ch_r);
            mixer_close(m);
        }
    }

    pthread_mutex_lock(&g_cirrus.lock);
    g_cirrus.action_state = 0;
    pthread_mutex_unlock(&g_cirrus.lock);
    ALOGI("cirrus_thread_func -");
    return NULL;
}

void sony_cirrus_amp_init(int card)
{
    pthread_mutex_lock(&g_cirrus.lock);
    if (g_cirrus.initialized) {
        pthread_mutex_unlock(&g_cirrus.lock);
        return;
    }

    g_cirrus.card = card;
    g_cirrus.enabled = property_get_bool("vendor.audio.enable.cirrus.speaker", true);
    g_cirrus.ta_status = 0;
    g_cirrus.ta_time = 0;
    g_cirrus.ambient[0] = 0x00;
    g_cirrus.ambient[1] = 0x00;
    g_cirrus.ambient[2] = 0x00;
    g_cirrus.ambient[3] = 0x17;
    reset_ch_cal(&g_cirrus.ch_l);
    reset_ch_cal(&g_cirrus.ch_r);

    if (!g_cirrus.enabled) {
        ALOGI("vendor.audio.enable.cirrus.speaker=false, bo qua");
        g_cirrus.initialized = true;
        pthread_mutex_unlock(&g_cirrus.lock);
        return;
    }

    g_cirrus.action_state = 1;
    g_cirrus.initialized = true;
    int rc = pthread_create(&g_cirrus.thread, NULL, cirrus_thread_func, NULL);
    if (rc != 0) {
        ALOGE("pthread_create cirrus_thread_func that bai: %d", rc);
        g_cirrus.action_state = 0;
        g_cirrus.thread_started = false;
    } else {
        g_cirrus.thread_started = true;
    }
    pthread_mutex_unlock(&g_cirrus.lock);
}

void sony_cirrus_amp_deinit(void)
{
    pthread_t th = 0;
    bool join = false;

    pthread_mutex_lock(&g_cirrus.lock);
    if (g_cirrus.thread_started) {
        th = g_cirrus.thread;
        g_cirrus.thread_started = false;
        join = true;
    }
    g_cirrus.initialized = false;
    pthread_mutex_unlock(&g_cirrus.lock);

    if (join)
        pthread_join(th, NULL);
}

int sony_cirrus_amp_check_fatal(void)
{
    pthread_mutex_lock(&g_cirrus.lock);
    bool skip = !g_cirrus.enabled || !g_cirrus.initialized || g_cirrus.action_state == 1;
    pthread_mutex_unlock(&g_cirrus.lock);
    if (skip)
        return 0;

    return cirrus_check_error_state();
}

int sony_cirrus_amp_set_param(void *parms)
{
    if (!parms)
        return 0;

    char val[32] = { 0 };
    if (str_parms_get_str(static_cast<struct str_parms *>(parms),
                          "cirrus_calib_ambient", val, sizeof(val)) >= 0) {
        ALOGW("cirrus_calib_ambient is unavailable");
    }
    return 0;
}

int sony_cirrus_amp_get_param(void *query, void *reply)
{
    if (!query || !reply)
        return 0;

    struct str_parms *q = static_cast<struct str_parms *>(query);
    struct str_parms *r = static_cast<struct str_parms *>(reply);
    char val[32] = { 0 };

    if (str_parms_get_str(q, "cirrus_action_state", val, sizeof(val)) >= 0) {
        pthread_mutex_lock(&g_cirrus.lock);
        int st = g_cirrus.action_state;
        pthread_mutex_unlock(&g_cirrus.lock);
        str_parms_add_int(r, "cirrus_action_state", st);
    }
    if (str_parms_get_str(q, "cirrus_error_state", val, sizeof(val)) >= 0) {
        str_parms_add_int(r, "cirrus_error_state", cirrus_check_error_state());
    }
    if (str_parms_get_str(q, "cirrus_calib_start", val, sizeof(val)) >= 0) {
        str_parms_add_int(r, "cirrus_calib_start", -1);
    }
    if (str_parms_get_str(q, "cirrus_fwdl_start", val, sizeof(val)) >= 0) {
        str_parms_add_int(r, "cirrus_fwdl_start", -1);
    }
    return 0;
}

#endif /* SONYCIRRUS_AMP_EXT */
