#define G_LOG_DOMAIN "copy"

#include "copy.h"

#include <limits.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>

#include <glib.h>

#ifdef __SSE2__
#include <emmintrin.h>
#endif

/* Smaller frame copies use memcpy: they stay in the cache without pushing
 * much out, and the test in copy_init only says something about large ones. */
#define STREAM_MIN_BYTES (64 * 1024)

/* What copy_init found faster for copy_frame_rows. */
static bool use_stream;

/* Rows without a gap between them are one block. */
static void
merge_rows(size_t *row_bytes, int *rows, size_t dst_stride, size_t src_stride)
{
    if (*rows > 1 && dst_stride == *row_bytes && src_stride == *row_bytes) {
        *row_bytes *= (size_t)*rows;
        *rows = 1;
    }
}

void
copy_rows(uint8_t *dst, size_t dst_stride, const uint8_t *src, size_t src_stride,
          size_t row_bytes, int rows)
{
    /* One large memcpy lets glibc use non-temporal stores, which it does not
     * for single rows. */
    merge_rows(&row_bytes, &rows, dst_stride, src_stride);
    for (int y = 0; y < rows; y++)
        memcpy(dst + (size_t)y * dst_stride, src + (size_t)y * src_stride, row_bytes);
}

void
copy_rows_stream(uint8_t *dst, size_t dst_stride, const uint8_t *src, size_t src_stride,
                 size_t row_bytes, int rows)
{
#ifdef __SSE2__
    size_t ahead;

    merge_rows(&row_bytes, &rows, dst_stride, src_stride);
    /* The hardware prefetcher stops at the 4 KiB page, so the next row is
     * fetched by hand. A prefetch never faults, also past the last row. */
    ahead = rows > 1 ? src_stride : 0;
    for (int y = 0; y < rows; y++) {
        uint8_t *d = dst + (size_t)y * dst_stride;
        const uint8_t *s = src + (size_t)y * src_stride;
        /* memcpy up to the target's first whole 64-byte line, and after its
         * last. */
        size_t i = MIN((64 - ((uintptr_t)d & 63)) & 63, row_bytes);

        memcpy(d, s, i);
        for (; i + 64 <= row_bytes; i += 64) {
            __m128i a, b, c, e;

            if (ahead)
                _mm_prefetch((const char *)s + ahead + i, _MM_HINT_T0);
            a = _mm_loadu_si128((const __m128i *)(s + i));
            b = _mm_loadu_si128((const __m128i *)(s + i + 16));
            c = _mm_loadu_si128((const __m128i *)(s + i + 32));
            e = _mm_loadu_si128((const __m128i *)(s + i + 48));
            _mm_stream_si128((__m128i *)(d + i), a);
            _mm_stream_si128((__m128i *)(d + i + 16), b);
            _mm_stream_si128((__m128i *)(d + i + 32), c);
            _mm_stream_si128((__m128i *)(d + i + 48), e);
        }
        memcpy(d + i, s + i, row_bytes - i);
    }
    /* Non-temporal stores are weakly ordered: they have to be out before the
     * client hears of the frame. */
    _mm_sfence();
#else
    copy_rows(dst, dst_stride, src, src_stride, row_bytes, rows);
#endif
}

static double
now_us(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e6 + (double)ts.tv_nsec / 1e3;
}

/* The frame copies since copy_log_stats last ran, by the rect's width in
 * pixels and by how they were copied. Only the main thread copies frames. */
static const struct {
    int below;
    const char *name;
} width_bins[] = {
    { 64, "1-63" },       { 256, "64-255" }, { 1024, "256-1023" },
    { 2048, "1024-2047" }, { INT_MAX, "2048+" },
};
#define N_WIDTH_BINS G_N_ELEMENTS(width_bins)

struct copy_stat {
    unsigned rects;
    double bytes, us;
};
static struct copy_stat stats[N_WIDTH_BINS][2];

void
copy_frame_rows(uint8_t *dst, size_t dst_stride, const uint8_t *src, size_t src_stride,
                size_t row_bytes, int rows)
{
    bool stream = use_stream && rows > 0 && row_bytes * (size_t)rows >= STREAM_MIN_BYTES;
    size_t bin = 0;
    double start = now_us();

    if (stream)
        copy_rows_stream(dst, dst_stride, src, src_stride, row_bytes, rows);
    else
        copy_rows(dst, dst_stride, src, src_stride, row_bytes, rows);

    if (rows <= 0 || !row_bytes)
        return;
    while (bin + 1 < N_WIDTH_BINS && row_bytes / 4 >= (size_t)width_bins[bin].below)
        bin++;
    stats[bin][stream].rects++;
    stats[bin][stream].bytes += (double)row_bytes * rows;
    stats[bin][stream].us += now_us() - start;
}

void
copy_log_stats(void)
{
    for (size_t bin = 0; bin < N_WIDTH_BINS; bin++) {
        for (int stream = 0; stream < 2; stream++) {
            struct copy_stat *st = &stats[bin][stream];

            if (st->rects)
                g_debug("%s px wide with %s: %u rect(s), %.1f MiB, %.0f us each, %.2f GB/s",
                        width_bins[bin].name, stream ? "non-temporal stores" : "memcpy",
                        st->rects, st->bytes / (1024 * 1024), st->us / st->rects,
                        st->us > 0 ? st->bytes / st->us / 1000 : 0.0);
            *st = (struct copy_stat){ 0 };
        }
    }
}

static int
compare_doubles(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;

    return (x > y) - (x < y);
}

void
copy_init(void)
{
#ifdef __SSE2__
    /* A packed 1024x768 rect, as the readback leaves it, into a 4K pool
     * buffer at an odd x, as the damage mostly is. The rects rotate through
     * more memory than a cache holds, as the frames do. */
    enum { WIDTH = 1024 * 4, HEIGHT = 768, STRIDE = 3840 * 4, N_SRC = 10, N_DST = 6, ROUNDS = 20 };
    size_t src_size = (size_t)N_SRC * WIDTH * HEIGHT;
    size_t dst_size = (size_t)STRIDE * (1080 + HEIGHT);
    /* Page-aligned, as the pixel buffer and the pool are. */
    uint8_t *src = mmap(NULL, src_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    uint8_t *dst = mmap(NULL, dst_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    double with_memcpy[ROUNDS], with_stream[ROUNDS], start = now_us();
    double median_memcpy, median_stream;

    if (src == MAP_FAILED || dst == MAP_FAILED) {
        g_message("no memory for the copy test: frames use memcpy");
        goto out;
    }
    /* Fault the pages in, so that the copies do not pay for that. */
    memset(src, 1, src_size);
    memset(dst, 0, dst_size);

    /* The two take turns, so that a change of clock speed hits both. */
    for (int round = 0, i = 0; round < ROUNDS; round++) {
        for (int stream = 0; stream < 2; stream++, i++) {
            const uint8_t *s = src + (size_t)(i % N_SRC) * WIDTH * HEIGHT;
            int slot = i % N_DST;
            uint8_t *d = dst + (size_t)(slot / 3) * 1080 * STRIDE +
                         ((size_t)(slot % 3) * 1280 + 1) * 4;
            double t = now_us();

            if (stream)
                copy_rows_stream(d, STRIDE, s, WIDTH, WIDTH, HEIGHT);
            else
                copy_rows(d, STRIDE, s, WIDTH, WIDTH, HEIGHT);
            (stream ? with_stream : with_memcpy)[round] = now_us() - t;
        }
    }

    qsort(with_memcpy, ROUNDS, sizeof(double), compare_doubles);
    qsort(with_stream, ROUNDS, sizeof(double), compare_doubles);
    median_memcpy = with_memcpy[ROUNDS / 2];
    median_stream = with_stream[ROUNDS / 2];
    /* A test this short is noisy in a VM. Longer runs found non-temporal
     * stores 20-30% faster on the CPUs tried, so memcpy has to win clearly. */
    use_stream = median_memcpy > 0.9 * median_stream;
    g_message("a 1024x768 rect copies in %.0f us with memcpy, %.0f us with non-temporal stores: "
              "frames use %s (tested in %.0f ms)",
              median_memcpy, median_stream, use_stream ? "non-temporal stores" : "memcpy",
              (now_us() - start) / 1000.0);

out:
    if (src != MAP_FAILED)
        munmap(src, src_size);
    if (dst != MAP_FAILED)
        munmap(dst, dst_size);
#endif
}
