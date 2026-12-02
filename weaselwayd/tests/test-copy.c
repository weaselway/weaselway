/*
 * The row copies, which need nothing to run. `make check` runs it.
 */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "copy.h"

typedef void copy_fn(uint8_t *dst, size_t dst_stride, const uint8_t *src, size_t src_stride,
                     size_t row_bytes, int rows);

/* Copies a rect of @row_bytes x @rows to @dst_offset in a buffer with rows
 * @dst_stride apart, and checks that it landed and nothing around it changed. */
static void
check(copy_fn *fn, size_t dst_offset, size_t dst_stride, size_t src_stride, size_t row_bytes,
      int rows)
{
    size_t src_size = src_stride * (size_t)rows + 64, dst_size = dst_stride * (size_t)rows + 64;
    uint8_t *src = malloc(src_size), *dst = malloc(dst_size), *want = malloc(dst_size);

    assert(src && dst && want);
    for (size_t i = 0; i < src_size; i++)
        src[i] = (uint8_t)(i * 7 + 3);
    memset(dst, 0xaa, dst_size);
    memcpy(want, dst, dst_size);
    for (int y = 0; y < rows; y++)
        memcpy(want + dst_offset + (size_t)y * dst_stride, src + 1 + (size_t)y * src_stride,
               row_bytes);

    fn(dst + dst_offset, dst_stride, src + 1, src_stride, row_bytes, rows);
    assert(!memcmp(dst, want, dst_size));
    free(src);
    free(dst);
    free(want);
}

static void
test_copy(copy_fn *fn)
{
    /* Strided on both sides, at odd offsets and widths. */
    for (size_t width = 0; width <= 300; width += 13)
        for (size_t x = 0; x < 20; x += 3)
            check(fn, x * 4, 512 * 4, width * 4 + 4, width * 4, 7);
    /* Packed on both sides: one block. */
    check(fn, 0, 64, 64, 64, 9);
    check(fn, 4, 4100, 4100, 4100, 300);
    /* Packed source into a strided target, as the readback does. */
    check(fn, 1001 * 4, 15360, 1024 * 4, 1024 * 4, 32);
    /* Nothing. */
    check(fn, 0, 64, 64, 64, 0);
}

int
main(void)
{
    test_copy(copy_rows);
    test_copy(copy_rows_stream);
    copy_init();
    test_copy(copy_frame_rows);
    printf("test-copy: ok\n");
    return 0;
}
