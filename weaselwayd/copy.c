#include "copy.h"

#include <string.h>

void
copy_rows(uint8_t *dst, size_t dst_stride, const uint8_t *src, size_t src_stride,
          size_t row_bytes, int rows)
{
    for (int y = 0; y < rows; y++)
        memcpy(dst + (size_t)y * dst_stride, src + (size_t)y * src_stride, row_bytes);
}
