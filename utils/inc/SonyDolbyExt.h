/*
 * Giao dien mo rong Dolby (DAP) cho QTI PAL theo cau truc 1VII.
 * PAL giu state DAP (profile/geq/ieq/den/volume) va day MSPP linear gain
 * xuong ResourceManager; khong dung bat ky thanh phan Dolby nao cua 5V.
 */

#ifndef SONY_DOLBY_EXT_H
#define SONY_DOLBY_EXT_H

#include <stddef.h>
#include <stdint.h>

#ifdef SONYDOLBY_EXT

#include <PalDefs.h>

class Stream;

/* Vong doi */
void sony_dolby_init(void);
void sony_dolby_deinit(void);
void sony_dolby_dump(void);

/* Key/value voi HAL (str_parms*) */
int sony_dolby_set_param(void *parms);
int sony_dolby_get_param(void *query, void *reply);

/* Vong doi stream / thiet bi */
void sony_dolby_stream_open(Stream *s, pal_stream_callback cb, uint64_t cookie);
void sony_dolby_stream_close(Stream *s);
void sony_dolby_stream_start(Stream *s);
void sony_dolby_device_start(pal_device_id_t dev_id);
void sony_dolby_device_stop(pal_device_id_t dev_id);

/* Truy van trang thai DAP */
int32_t sony_dolby_get_dap_status(void);
int32_t sony_dolby_get_dap_profile(void);
const char *sony_dolby_get_codec_name(void);
int32_t sony_dolby_get_dap_geq_gains(int32_t *gains, size_t max);
int32_t sony_dolby_get_dap_ieq_gains(int32_t *gains, size_t max);
int32_t sony_dolby_get_dap_den_amount(void);

/* Dang ky ap dung MSPP linear gain cho speaker (duong PAL_PARAM_ID_MSPP_LINEAR_GAIN) */
int sony_dolby_apply_mspp_gain(int32_t gain);

/* Trang thai cong tac Game EQ (somc_eq_enable) de module khac doc chung */
int32_t sony_dolby_get_game_eq_enabled(void);

#endif /* SONYDOLBY_EXT */
#endif /* SONY_DOLBY_EXT_H */
