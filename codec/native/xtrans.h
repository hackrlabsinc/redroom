#pragma once
#include <stddef.h>
#include <stdint.h>

// What `xtrans.c` needs to know about a photo.
typedef struct {
    // The top left of the photo. Each row is `pitch` numbers after the one before.
    const uint16_t *sites;
    size_t pitch;
    int width, height;
    // Where the rows that `redroom_xtrans_row` gives start.
    int crop_top, crop_left;
    // The color of each site in rows of 6, which repeat: 0 red, 1 green, 2 blue.
    uint8_t pattern[36];
    // What to take off each color, and then to multiply it by for a white of 65535.
    int black[3];
    float scale[3];
    // From balanced camera colors to XYZ, with 1 for each number of white.
    float camera_to_xyz[3][3];
} xtrans_photo_t;

// Returns 0 if the pattern isn't the one of X-Trans, the photo is too small or memory is short.
uint64_t xtrans_open(const xtrans_photo_t *photo);
