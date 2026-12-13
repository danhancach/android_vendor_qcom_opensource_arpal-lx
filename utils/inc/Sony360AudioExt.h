/*
 * Giao dien mo rong 360 Reality Audio / 360 Upmix cho QTI PAL,
 * port theo kien truc Xperia 1 VII.
 *
 * Pham vi: chi giu trang thai (state) va phan anh dung thiet bi dang dung.
 * DSP 360 da chay o libtsrmspataidl.so qua duong spatializer cua audioflinger,
 * khong xu ly PCM trong PAL.
 */

#ifndef SONY_360_AUDIO_EXT_H
#define SONY_360_AUDIO_EXT_H

#include <stdint.h>

#ifdef SONY360_EXT

#include <PalDefs.h>

class Stream;

/* Vong doi */
void sony_360_audio_init(void);
void sony_360_audio_deinit(void);
void sony_360_audio_dump(void);

/* Key/value voi HAL (param 1003 / 1004) */
int sony_360_audio_set_param(void *parms);
int sony_360_audio_get_param(void *query, void *reply);

/* Theo doi stream ra de biet thiet bi dang phat */
void sony_360_audio_stream_open(Stream *s);
void sony_360_audio_stream_close(Stream *s);

/* Cap nhat tap thiet bi ra: quyet dinh upmix_device / 360ra_upmix_headphone */
int sony_360_audio_update_devices(Stream *s);

/* Cap nhat loai codec MHA khi stream bat dau */
int sony_360_audio_stream_update_mpha_codec_type(int codec_type);

/* Truy van trang thai */
int sony_360_audio_is_360ra_processed(void);
int sony_360_audio_is_upmix_processed(void);
int sony_360_audio_get_upmix_enable(void);
int sony_360_audio_get_upmix_personalized(void);
int sony_360_audio_get_mpha_codec_type(void);
int sony_360_audio_get_mpha_box_type(void);
int sony_360_audio_get_is_upmix_supported_pkg(const char *pkg);

#endif /* SONY360_EXT */
#endif /* SONY_360_AUDIO_EXT_H */
