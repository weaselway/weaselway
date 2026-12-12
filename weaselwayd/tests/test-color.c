/*
 * The cursor's PQ to sRGB conversion. `make check` runs it.
 */

#include <assert.h>
#include <stdio.h>

#include "color.h"

int
main(void)
{
    /* B G R A. PQ 148/255 is 203 nits; BT.2020 red at that level. */
    uint8_t px[4][4] = {
        { 148, 148, 148, 255 },
        { 0, 0, 148, 255 },
        { 0, 0, 0, 255 },
        { 148, 148, 148, 0 },
    };

    assert(color_cursor_white(&px[0][0], 4) > 200 && color_cursor_white(&px[0][0], 4) < 206);
    /* Black alone: 203. A white past 1000 nits is sRGB: 0. */
    assert(color_cursor_white(&px[2][0], 1) == 203);
    assert(color_cursor_white((const uint8_t[]){ 230, 230, 230, 255 }, 1) == 0);

    color_pq_to_srgb(&px[0][0], 4, 203);
    for (int c = 0; c < 3; c++)
        assert(px[0][c] == 255 && px[2][c] == 0);
    /* BT.2020 red is outside sRGB: red clips to 255, the rest to 0. */
    assert(px[1][2] == 255 && px[1][1] == 0 && px[1][0] == 0);
    assert(px[0][3] == 255 && px[3][3] == 0);

    printf("test-color: ok\n");
    return 0;
}
