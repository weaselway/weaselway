/*
 * Copying rows of pixels between buffers whose rows are some stride apart.
 */

#ifndef WEASELWAY_COPY_H
#define WEASELWAY_COPY_H

#include <stddef.h>
#include <stdint.h>

/* @rows rows of @row_bytes, between two buffers whose rows are @dst_stride
 * and @src_stride bytes apart. */
void copy_rows(uint8_t *dst, size_t dst_stride, const uint8_t *src, size_t src_stride,
               size_t row_bytes, int rows);

#endif
