/*
 * Giao dien mo rong DSEE Ultimate cho QTI PAL (theo kien truc 1VII: chi luu state)
 */

#ifndef SONY_DSEE_EXT_H
#define SONY_DSEE_EXT_H

#include <stdint.h>

#ifdef SONYDSEE_EXT

#include <PalDefs.h>

class Stream;

void sony_dsee_init();
void sony_dsee_deinit();
int sony_dsee_set_param(void *parms);
int sony_dsee_get_param(void *query, void *reply);
void sony_dsee_stream_open(Stream *s, pal_stream_callback cb, uint64_t cookie);
void sony_dsee_stream_close(Stream *s);

#endif /* SONYDSEE_EXT */
#endif /* SONY_DSEE_EXT_H */
