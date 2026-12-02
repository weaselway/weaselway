/*
 * Copying rows of pixels between buffers whose rows are some stride apart.
 */

#ifndef WEASELWAY_COPY_H
#define WEASELWAY_COPY_H

#include <stddef.h>
#include <stdint.h>

/* Times memcpy against non-temporal stores on a rect like the ones
 * copy_frame_rows gets, and picks one for it: non-temporal stores, unless
 * memcpy is clearly faster. Once, at startup, in about 50 ms. */
void copy_init(void);

/* @rows rows of @row_bytes, between two buffers whose rows are @dst_stride
 * and @src_stride bytes apart. With memcpy: for pixels that are read again
 * soon. */
void copy_rows(uint8_t *dst, size_t dst_stride, const uint8_t *src, size_t src_stride,
               size_t row_bytes, int rows);

/* The same with non-temporal stores, which go to memory past the cache.
 * memcpy where the CPU has none. */
void copy_rows_stream(uint8_t *dst, size_t dst_stride, const uint8_t *src, size_t src_stride,
                      size_t row_bytes, int rows);

/* The same for pixels on their way to the client, which this process does
 * not read again: large copies with what copy_init found faster. Counted for
 * copy_log_stats. */
void copy_frame_rows(uint8_t *dst, size_t dst_stride, const uint8_t *src, size_t src_stride,
                     size_t row_bytes, int rows);

/* The bandwidth of the frame copies since the last call, by rect width, at
 * debug level (--verbose, or G_MESSAGES_DEBUG=copy). */
void copy_log_stats(void);

#endif
