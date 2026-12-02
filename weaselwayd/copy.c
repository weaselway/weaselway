#include "copy.h"

#include <string.h>

void
copy_rows(uint8_t *dst, size_t dst_stride, const uint8_t *src, size_t src_stride,
          size_t row_bytes, int rows)
{
    /* Rows without a gap between them are one block. One large memcpy lets
     * glibc use non-temporal stores, which it does not for single rows. */
    if (rows > 1 && dst_stride == row_bytes && src_stride == row_bytes) {
        row_bytes *= (size_t)rows;
        rows = 1;
    }
    for (int y = 0; y < rows; y++)
        memcpy(dst + (size_t)y * dst_stride, src + (size_t)y * src_stride, row_bytes);
}
