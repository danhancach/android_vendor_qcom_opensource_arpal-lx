/*
 * Giao dien mo rong Misc cho QTI PAL theo cau truc 1VII.
 * Giu policy: app whitelist, mic preferred 1/2/3, invalid track, effect state,
 * check_write_skip va invalidate_out_track (thread rieng nhu blob).
 */

#ifndef SONY_MISC_EXT_H
#define SONY_MISC_EXT_H

#include <stddef.h>
#include <stdint.h>

#ifdef SONYMISC_EXT

#include <PalDefs.h>

class Stream;

/* Vong doi */
void sony_misc_init(void);
void sony_misc_deinit(void);
void sony_misc_dump(void);

/* Key/value voi HAL */
int sony_misc_set_param(void *parms);
int sony_misc_get_param(void *query, void *reply);

/* Vong doi stream */
void sony_misc_stream_open(Stream *s, pal_stream_direction_t dir);
void sony_misc_stream_close(Stream *s);

/* Loc stream: 1 = bo qua (khong ghi xuong DSP) */
int sony_misc_check_write_skip(Stream *s);

/* Mic preferred cho stream input (1st/2nd/3rd) */
int sony_misc_mic_preferred(Stream *s, int mic_index);
int sony_misc_stream_i_mic_change_needed(Stream *s);

/* Cau hinh mic theo custom key (address, audio-source, ...) */
int sony_misc_update_custom_config(const char *custom_key, const char *custom_value);

/* Getter policy */
int sony_misc_audiorec_mic_enabled(void);
int sony_misc_unprocess_mic_enabled(void);
int sony_misc_camcorder_handset_mic_enabled(void);
int sony_misc_camcorder_speaker_mic_enabled(void);
int sony_misc_voicerec_mic_enabled(void);
int sony_misc_audiorec_headset_mic_enabled(void);
int sony_misc_camcorder_headset_mic_enabled(void);
int sony_misc_voip_tx_enabled(void);
int sony_misc_2nd_mic_enabled(void);

/* Effect/upmix/game state doc tu key HAL */
int sony_misc_effect_upmix_setting(void);
int sony_misc_restrict_upmix(void);
int sony_misc_effect_dsee_setting(void);
int sony_misc_effect_dolby_setting(void);
int sony_misc_enable_360ra(void);
int sony_misc_dolby_decoder(void);

#endif /* SONYMISC_EXT */
#endif /* SONY_MISC_EXT_H */
