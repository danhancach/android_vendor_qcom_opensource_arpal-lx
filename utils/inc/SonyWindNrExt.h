/*
 * Giao dien mo rong Wind NR (giam tieng on gio) cho QTI PAL theo cau truc 1VII:
 * PAL giu state + dieu khien effect DNNR qua wrapper SNPE cua may (HTP v73),
 * khong mang phan xu ly PCM cua ZNR vao day.
 */

#ifndef SONY_WIND_NR_EXT_H
#define SONY_WIND_NR_EXT_H

#include <stddef.h>
#include <stdint.h>

#if defined(SONYDSEE_EXT) || defined(SONY_WIND_NR_EXT)

#include <PalDefs.h>

class Stream;

/* Vong doi: init se boot SNPE wrapper neu co */
void sony_wind_nr_init(void);
void sony_wind_nr_deinit(void);
void sony_wind_nr_dump(void);

/* Key/value voi HAL */
int sony_wind_nr_set_param(void *parms);
int sony_wind_nr_get_parameters(void *query, void *reply);

/* Vong doi stream input */
void sony_wind_nr_stream_in_open(Stream *s, pal_stream_callback cb, uint64_t cookie);
void sony_wind_nr_stream_in_close(Stream *s);
void sony_wind_nr_stream_in_start(Stream *s);
void sony_wind_nr_stream_in_stop(Stream *s);

/* Xu ly buffer doc: chi goi effect DNNR da tao, khong tu loc PCM */
int sony_wind_nr_stream_process(Stream *s, void *buf, size_t bytes);

/* Tham so timing cho effect (do tre / so khung) */
int sony_wind_nr_get_input_cfg(int64_t *time_ns_offset, int64_t *frame_count_offset);

/* Cap nhat tap thiet bi dang dung cho stream input */
int sony_wind_nr_update_devices(Stream *s);

/* Doc dau moi chu ky read (sau khi doi thiet bi) */
int sony_wind_nr_stream_read_begin(Stream *s);

/* Effect add/remove tu HAL (param 1007) */
int sony_wind_nr_add_remove_effect(Stream *s, void *effect, bool enable);

/* Trang thai */
bool sony_wind_nr_get_enabled(void);
bool sony_wind_nr_get_game_enhancer_active(void);
int sony_wind_nr_stream_in_get_dnnr_active(Stream *s);

#endif /* SONYDSEE_EXT || SONY_WIND_NR_EXT */
#endif /* SONY_WIND_NR_EXT_H */
