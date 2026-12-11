/*
 * Giao dien mo rong Wind NR (giam tieng on gio) cho QTI PAL,
 * port theo logic tu libar-pal.so stock Xperia 5 V.
 */

#ifndef SONY_WIND_NR_EXT_H
#define SONY_WIND_NR_EXT_H

#include <stdint.h>

#ifdef SONYDSEE_EXT

#include <PalDefs.h>

class Stream;

int sony_wind_nr_set_param(void *parms);
int sony_wind_nr_get_param(void *query, void *reply);
void sony_wind_nr_stream_open(Stream *s, pal_stream_callback cb, uint64_t cookie);
void sony_wind_nr_stream_close(Stream *s);
int sony_wind_nr_add_remove_effect(Stream *s, void *effect, bool enable);
bool sony_wind_nr_get_enabled();

#endif /* SONYDSEE_EXT */
#endif /* SONY_WIND_NR_EXT_H */
