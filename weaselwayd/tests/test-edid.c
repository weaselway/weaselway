/*
 * The EDIDs weaselwayd gives the outputs. `make check` runs it; with a
 * directory argument it also writes both variants there, for di-edid-decode.
 */

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "edid.h"

static void
check_sum(const uint8_t *block)
{
    uint8_t sum = 0;

    for (int i = 0; i < 128; i++)
        sum += block[i];
    assert(sum == 0);
}

static void
write_file(const char *dir, const char *name, const uint8_t *data, size_t size)
{
    char path[4096];
    FILE *f;

    snprintf(path, sizeof(path), "%s/%s", dir, name);
    f = fopen(path, "wb");
    assert(f);
    assert(fwrite(data, 1, size, f) == size);
    assert(fclose(f) == 0);
}

int
main(int argc, char **argv)
{
    static const uint8_t header[8] = { 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00 };
    /* The OLED of the test machine, as DXGI reports it. */
    const struct hdr_info hdr = {
        .flags = 1,
        .sdr_white = 240,
        .max_luminance = 20000,
        .max_full_frame = 500,
        .min_luminance = 5,
        .primaries = { 34000, 16000, 13250, 34500, 7500, 2300, 15635, 16450 },
    };
    uint8_t sdr[EDID_MAX_SIZE], hdr_edid[EDID_MAX_SIZE];

    assert(edid_luminance_code(0) == 0);
    assert(edid_luminance_code(50) == 0);
    assert(edid_luminance_code(80) == 22);
    assert(edid_luminance_code(500) == 106);
    assert(edid_luminance_code(1100) == 143);
    assert(edid_luminance_code(20000) == 255);
    /* 0.1 nits under 500: 255 * sqrt(100 * 0.1 / 500) = 36.06. */
    assert(edid_min_luminance_code(1000, 500) == 36);
    assert(edid_min_luminance_code(1000, 0) == 0);

    assert(edid_build(sdr, 2, NULL) == 128);
    assert(!memcmp(sdr, header, sizeof(header)));
    check_sum(sdr);
    assert(sdr[8] == 0x5e && sdr[9] == 0xf9);
    assert(sdr[12] == 3 && sdr[13] == 0 && sdr[14] == 0 && sdr[15] == 0);
    assert(sdr[18] == 1 && sdr[19] == 4);
    assert(sdr[24] == 0x06 && sdr[126] == 0);
    /* sRGB red x 0.640 is 655 in 10 bits; white y 0.329 is 337. */
    assert(sdr[27] == 655 >> 2 && (sdr[25] >> 6) == (655 & 3));
    assert(sdr[34] == 337 >> 2 && (sdr[26] & 3) == (337 & 3));
    assert(!memcmp(sdr + 77, "Weaselway\n   ", 13));

    assert(edid_build(hdr_edid, 0, &hdr) == 256);
    check_sum(hdr_edid);
    check_sum(hdr_edid + 128);
    assert(hdr_edid[12] == 1);
    assert(hdr_edid[24] == 0x02 && hdr_edid[126] == 1);
    /* Red x 0.680 is 696 in 10 bits. */
    assert(hdr_edid[27] == 696 >> 2);
    assert(hdr_edid[128] == 0x02 && hdr_edid[130] == 15);
    assert(hdr_edid[132] == 0xe3 && hdr_edid[133] == 0x05 && hdr_edid[134] == 0x80);
    assert(hdr_edid[136] == 0xe6 && hdr_edid[137] == 0x06 && hdr_edid[138] == 0x05);
    assert(hdr_edid[140] == 255 && hdr_edid[141] == 106);
    /* 0.0005 nits under 20000: 255 * sqrt(2.5e-6) = 0.4. */
    assert(hdr_edid[142] == 0);

    if (argc > 1) {
        write_file(argv[1], "sdr.edid", sdr, 128);
        write_file(argv[1], "hdr.edid", hdr_edid, 256);
    }
    printf("test-edid: ok\n");
    return 0;
}
