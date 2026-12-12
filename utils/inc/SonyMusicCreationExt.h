/*
 * Giao dien mo rong Music Creation cho QTI PAL theo cau truc 1VII.
 * Che do "music creation" giu monitoring (codec loopback) va bo xu ly DSP
 * de app thu am nghe dung tin hieu goc.
 */

#ifndef SONY_MUSIC_CREATION_EXT_H
#define SONY_MUSIC_CREATION_EXT_H

#include <stddef.h>
#include <stdint.h>

#ifdef SONYMUSICCREATION_EXT

#include <PalDefs.h>

class Stream;

/* Vong doi */
void sony_music_creation_init(void);
void sony_music_creation_deinit(void);

/* Vong doi thiet bi */
void sony_music_creation_device_connect(pal_device_id_t dev_id);
void sony_music_creation_device_disconnect(pal_device_id_t dev_id);

/* Mode music creation bat/tat */
void sony_music_creation_set_mode(int mode);

/* Key/value voi HAL */
int sony_music_creation_set_param(void *parms);
int sony_music_creation_get_param(void *query, void *reply);

/* Kiem tra mode dang bat */
int sony_music_creation_is_active(void);

#endif /* SONYMUSICCREATION_EXT */
#endif /* SONY_MUSIC_CREATION_EXT_H */
