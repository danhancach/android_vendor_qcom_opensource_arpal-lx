/*
 * Giao dien mo rong DSEE Ultimate cho QTI PAL (port tu stock Sony pdx237)
 */

#ifndef SONY_DSEE_EXT_H
#define SONY_DSEE_EXT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef SONYDSEE_EXT

#include <PalDefs.h>

class Stream;

extern "C" {
void *createSonyDseeHx(int32_t inRate, int32_t outRate, uint32_t codecFmt,
                       int32_t avgBitrate, uint32_t fragmentSize,
                       uint16_t channels, int32_t dstFmt);
void deleteSonyDseeHx(void *handle);
bool processSonyDseeHx(void *handle, const void *inBuf, size_t inLen,
                       void **outBuf, size_t *outLen);
bool drainSonyDseeHx(void *handle, void **outBuf, size_t *outLen);
void dumpSonyDseeHx(void *handle, int fd);
}

void sony_dsee_init();
void sony_dsee_deinit();
int sony_dsee_set_param(void *parms);
int sony_dsee_get_param(void *query, void *reply);
void sony_dsee_stream_open(Stream *s, pal_stream_callback cb, uint64_t cookie);
void sony_dsee_stream_close(Stream *s);
void sony_dsee_stream_start(Stream *s);
void sony_dsee_stream_drain(Stream *s);
void sony_dsee_stream_flush(Stream *s);
void sony_dsee_stream_update_devices(Stream *s);
bool sony_dsee_stream_write(Stream *s, struct pal_buffer *buf,
                            struct pal_buffer *out);
uint32_t sony_dsee_stream_get_latency(Stream *s);

#endif /* SONYDSEE_EXT */
#endif /* SONY_DSEE_EXT_H */
