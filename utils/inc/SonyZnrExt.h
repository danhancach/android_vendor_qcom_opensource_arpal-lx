/*
 * Giao dien mo rong Zoom Noise Reduction (ZNR) inline trong QTI PAL,
 * port theo kien truc Xperia 1 VII.
 */

#ifndef SONY_ZNR_EXT_H
#define SONY_ZNR_EXT_H

#include <stdint.h>

#ifdef SONYDSEE_EXT

#include <PalDefs.h>

class Stream;

void sony_znr_stream_open(Stream *s);
void sony_znr_process(Stream *s, void *buf, int32_t size);
void sony_znr_stream_close(Stream *s);

#endif /* SONYDSEE_EXT */
#endif /* SONY_ZNR_EXT_H */
