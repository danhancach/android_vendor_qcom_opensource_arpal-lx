/*
 * Giao dien mo rong Fade-In cho QTI PAL.
 * Port theo cau truc libar-pal 1VII: PAL giu state mode/call/speakerphone va
 * thuc hien ramp bien do tren buffer PCM khi stream bat dau phat.
 */

#ifndef SONY_FADE_IN_EXT_H
#define SONY_FADE_IN_EXT_H

#include <stddef.h>
#include <stdint.h>

#ifdef SONYFADEIN_EXT

#include <PalDefs.h>

class Stream;

/* Khoi tao / huy trang thai fade-in */
void sony_fade_in_init(void);
void sony_fade_in_deinit(void);

/* Doi mode am thanh de quyet dinh co fade hay khong */
void sony_fade_in_set_mode(int new_mode, int is_call);

/* Thiet bi ra bat dau / ket thuc (speaker la truong hop chinh) */
void sony_fade_in_device_start(pal_device_id_t dev_id);
void sony_fade_in_device_stop(pal_device_id_t dev_id);

/* Ap ramp len buffer PCM 16-bit; tra ve so byte da xu ly (0 = khong lam gi) */
size_t sony_fade_in_process(void *buf, size_t bytes, uint32_t channels,
                            uint32_t sample_rate, uint32_t bit_width);

#endif /* SONYFADEIN_EXT */
#endif /* SONY_FADE_IN_EXT_H */
