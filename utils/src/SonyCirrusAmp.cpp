/*
 * Nap firmware DSP1 cho amp loa Cirrus CS35L45 - port tu blob libar-pal Sony.
 * Trinh tu: DSP1 Firmware -> DSP1 Preload Switch -> DSP1 Boot Switch.
 */

#define LOG_TAG "PAL: SonyCirrusAmp"

#ifdef SONYCIRRUS_AMP_EXT

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <log/log.h>
#include <tinyalsa/asoundlib.h>

#include "SonyCirrusAmp.h"

#define AMP_CTL_BUF        64
#define AMP_SET_RETRY      10
#define AMP_OPEN_RETRY     30
#define AMP_OPEN_DELAY_US  100000

/* Tao ten control co tien to kenh L/R */
static void amp_ctl_name(const char *base, const char *ch, char *out, size_t sz)
{
    if (!ch || ch[0] == '\0')
        snprintf(out, sz, "%s", base);
    else
        snprintf(out, sz, "%s %s", ch, base);
}

static int amp_get(struct mixer *m, const char *name)
{
    struct mixer_ctl *ctl = mixer_get_ctl_by_name(m, name);

    if (!ctl) {
        ALOGE("thieu control '%s'", name);
        return -ENOENT;
    }
    return mixer_ctl_get_value(ctl, 0);
}

static int amp_set_bool(struct mixer *m, const char *name, int val)
{
    struct mixer_ctl *ctl = mixer_get_ctl_by_name(m, name);

    if (!ctl) {
        ALOGE("thieu control '%s'", name);
        return -ENOENT;
    }
    return mixer_ctl_set_value(ctl, 0, val);
}

static int amp_set_enum(struct mixer *m, const char *name, const char *val)
{
    struct mixer_ctl *ctl = mixer_get_ctl_by_name(m, name);

    if (!ctl) {
        ALOGE("thieu enum control '%s'", name);
        return -ENOENT;
    }
    return mixer_ctl_set_enum_by_string(ctl, val);
}

static int amp_wait(struct mixer *m, const char *name, int target, int retries)
{
    for (int i = 0; i < retries; i++) {
        if (amp_get(m, name) == target)
            return 0;
        usleep(10000);
    }
    return -ETIMEDOUT;
}

static int amp_enable_channel(struct mixer *m, const char *ch)
{
    char ctl_fw[AMP_CTL_BUF];
    char ctl_pre[AMP_CTL_BUF];
    char ctl_boot[AMP_CTL_BUF];
    int ret;

    amp_ctl_name("DSP1 Firmware", ch, ctl_fw, sizeof(ctl_fw));
    amp_ctl_name("DSP1 Preload Switch", ch, ctl_pre, sizeof(ctl_pre));
    amp_ctl_name("DSP1 Boot Switch", ch, ctl_boot, sizeof(ctl_boot));

    /* DSP1 da chay san: khong nap lai de tranh reset firmware giua luc phat */
    if (amp_get(m, ctl_pre) == 1 && amp_get(m, ctl_boot) == 1) {
        ALOGI("[%s] DSP1 da boot san, bo qua", ch);
        return 0;
    }

    /* Ha preload truoc khi doi firmware, cho kernel flush boot_work */
    if (amp_get(m, ctl_pre) != 0) {
        ret = amp_set_bool(m, ctl_pre, 0);
        if (ret < 0)
            return ret;
        ret = amp_wait(m, ctl_pre, 0, AMP_SET_RETRY);
        if (ret < 0)
            return ret;
        usleep(10000);
    }

    ret = amp_set_enum(m, ctl_fw, "Protection");
    if (ret < 0)
        return ret;

    ret = amp_set_bool(m, ctl_pre, 1);
    if (ret < 0)
        return ret;
    ret = amp_wait(m, ctl_pre, 1, AMP_SET_RETRY);
    if (ret < 0)
        return ret;

    /* Bat DSP1 xuat PCM ra amp */
    if (amp_get(m, ctl_boot) != 1) {
        ret = amp_set_bool(m, ctl_boot, 1);
        if (ret < 0)
            return ret;
        ret = amp_wait(m, ctl_boot, 1, AMP_SET_RETRY);
        if (ret < 0)
            return ret;
    }

    ALOGI("[%s] preload=%d boot=%d", ch, amp_get(m, ctl_pre), amp_get(m, ctl_boot));
    return 0;
}

void sony_cirrus_amp_init(int card)
{
    struct mixer *m = NULL;

    for (int i = 0; i < AMP_OPEN_RETRY; i++) {
        m = mixer_open(card);
        if (m)
            break;
        usleep(AMP_OPEN_DELAY_US);
    }
    if (!m) {
        ALOGE("khong mo duoc mixer card %d (errno %d)", card, errno);
        return;
    }

    /* Thu tu giong blob: R truoc, L sau */
    if (amp_enable_channel(m, "R") < 0)
        ALOGE("nap firmware kenh R that bai");
    if (amp_enable_channel(m, "L") < 0)
        ALOGE("nap firmware kenh L that bai");

    mixer_close(m);
}

#endif /* SONYCIRRUS_AMP_EXT */
