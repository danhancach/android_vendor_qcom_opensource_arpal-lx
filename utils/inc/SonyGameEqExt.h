/*
 * Giao dien mo rong Game EQ cho QTI PAL, port theo cau truc Xperia 1 VII.
 *
 * Cau truc 1VII: PAL tao 4 effect equalizer1..4 (bundle1..4) qua AELI
 * (audio_effect_library_t), roi goi process() tren buffer PCM khi stream phat.
 * Khong tu viet thuat toan biquad — dung dung 4 wrapper co san tren may.
 */

#ifndef SONY_GAME_EQ_EXT_H
#define SONY_GAME_EQ_EXT_H

#include <stddef.h>
#include <stdint.h>

#ifdef SONYGAMEEQ_EXT

#include <PalDefs.h>

class Stream;

/* Vong doi */
void sony_game_eq_init(void);
void sony_game_eq_deinit(void);
void sony_game_eq_dump(void);

/* Trang thai bat/tat: somc_eq_enable (cong tac EQ) + game_enhancer_active */
int sony_game_eq_init_check(void);

/* Vong doi stream */
void sony_game_eq_stream_open(Stream *s);
void sony_game_eq_stream_start(Stream *s);
void sony_game_eq_stream_close(Stream *s);

/* Xu ly PCM 16-bit interleaved; tra ve so byte da xu ly (0 = khong lam gi) */
size_t sony_game_eq_stream_pcm_write(Stream *s, void *buf, size_t bytes);

/* Key/value voi HAL (param 1003 / 1004) */
int sony_game_eq_set_param(void *parms);
int sony_game_eq_get_param(void *query, void *reply);

#endif /* SONYGAMEEQ_EXT */
#endif /* SONY_GAME_EQ_EXT_H */
