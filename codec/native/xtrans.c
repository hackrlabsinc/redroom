// Demosaics X-Trans sensors with the algorithm of Frank Markesteijn, in one pass. It follows
// `xtrans_interpolate` of LibRaw (LGPL 2.1 or CDDL 1.0) and gives the same numbers.
//
// For each pixel it guesses green in four directions, and the other colors from that. Then it takes
// the directions in which the colors around the pixel change the least.
//
// Colors repeat every 6 sites, so each row is kept as 6 parts: part `p` has the sites `p`, `p + 6`,
// `p + 12` and so on. All sites of a part take the same steps, many at once.
#include "xtrans.h"
#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#pragma STDC FP_CONTRACT OFF

#if defined(__x86_64__) && defined(__linux__)
#define FAST __attribute__((target_clones("avx2", "default")))
#else
#define FAST
#endif
#define INLINE static inline __attribute__((always_inline))
// The parts that a loop reads are never the ones that it writes.
#define EACH(k, range) _Pragma("clang loop vectorize(assume_safety)") for (int k = (range).from; k < (range).to; k++)

enum {
    PATTERN = 6,
    DIRECTIONS = 4,
    // Tiles overlap, since their edges have too few neighbors.
    TILE = 512,
    TILE_STEP = TILE - 16,
    EDGE = 3,
    BORDER = 8,
    // How many sites a part has for each row of a tile, with some to spare on both sides.
    PART = 96,
    SITE_ROWS = 16,
    LAB_ROWS = 4,
    CHANGE_ROWS = 4,
    CALM_ROWS = 8,
    BAND = 96,
};

typedef uint16_t part16_t[PATTERN][PART];

// What a tile needs of its last few rows. Row `y` is at `y` modulo the number of rows kept.
typedef struct {
    struct {
        part16_t site, least, most;
        part16_t rgb[DIRECTIONS][3];
    } rows[SITE_ROWS];
    int16_t lab[LAB_ROWS][DIRECTIONS][3][PATTERN][PART];
    float change[CHANGE_ROWS][DIRECTIONS][PATTERN][PART];
    // How many of the 9 pixels around change little.
    uint8_t calm[CALM_ROWS][DIRECTIONS][PATTERN][PART];
} tile_t;

typedef struct { int y, x; } offset_t;
typedef struct { int from, to; } range_t;

typedef struct {
    xtrans_photo_t photo;
    // The one green site in each 3 by 3 sites with red and blue on all four sides.
    int lone_y, lone_x;
    // The sites around each of those 3 by 3 with green, or without it around green ones.
    offset_t around[3][3][8];
    uint16_t *sites;
    // The limits of green at sites that aren't green.
    uint16_t *least, *most;
    uint16_t (*out)[3];
    float *cube_roots;
} xtrans_t;

INLINE int color_at(const xtrans_t *x, int row, int column) { return x->photo.pattern[(row + 6) % 6 * 6 + (column + 6) % 6]; }
INLINE int lower(int a, int b) { return a < b ? a : b; }
INLINE int higher(int a, int b) { return a > b ? a : b; }
INLINE int magnitude(int a) { return a < 0 ? -a : a; }
INLINE uint16_t clip(int v) { return (uint16_t)lower(higher(v, 0), 65535); }

static int steps(int length) { return length > 19 + EDGE ? (length - 19 - EDGE + TILE_STEP - 1) / TILE_STEP : 0; }

void redroom_xtrans_close(uint64_t handle) {
    xtrans_t *x = (xtrans_t *)(uintptr_t)handle;
    free(x->sites);
    free(x->least);
    free(x->most);
    free(x->out);
    free(x->cube_roots);
    free(x);
}

// Whether red and blue are where this expects them, around the green of `lone_y` and `lone_x`.
static bool has_known_pattern(const xtrans_t *x) {
    for (int row = 0; row < 6; row++) for (int column = 0; column < 6; column++) {
        int color = color_at(x, row, column);
        bool is_green = (row % 3 == x->lone_y) == (column % 3 == x->lone_x);
        if (color > 2 || (color == 1) != is_green) return false;
        // The same place of the next 3 by 3 has the other color, and so has the other side.
        if (!is_green && (color_at(x, row, column + 3) != 2 - color || color_at(x, row + 3, column) != 2 - color)) return false;
    }
    int row = x->lone_y, column = x->lone_x;
    return color_at(x, row, column + 1) == color_at(x, row, column + 5) && color_at(x, row + 1, column) == color_at(x, row + 5, column)
        && color_at(x, row, column + 1) != color_at(x, row + 1, column);
}

static bool find_neighbors(xtrans_t *x) {
    static const int8_t turns[12] = {1, 0, 0, 1, -1, 0, 0, -1, 1, 0, 0, 1};
    static const int8_t shapes[2][16] = {
        {0, 1, 0, -1, 2, 0, -1, 0, 1, 1, 1, -1, 0, 0, 0, 0},
        {0, 1, 0, -2, 1, 0, -2, 0, 1, 1, -2, -2, 1, -1, -1, 1},
    };
    x->lone_y = x->lone_x = -1;
    for (int row = 0; row < 3; row++) for (int column = 0; column < 3; column++) {
        int others = 0;
        for (int d = 0; d < 10; d += 2) {
            const int8_t *turn = turns + d;
            int is_green = color_at(x, row, column) == 1;
            others = color_at(x, row + turn[0], column + turn[2]) == 1 ? 0 : others + 1;
            if (others == 4) {
                x->lone_y = row;
                x->lone_x = column;
            }
            if (others != is_green + 1) continue;
            for (int i = 0; i < 8; i++) {
                int a = shapes[is_green][i * 2], b = shapes[is_green][i * 2 + 1];
                x->around[row][column][i ^ (is_green * 2 & d)] = (offset_t){turn[0] * a + turn[1] * b, turn[2] * a + turn[3] * b};
            }
        }
    }
    return x->lone_y >= 0 && has_known_pattern(x);
}

uint64_t xtrans_open(const xtrans_photo_t *photo) {
    if (photo->width < TILE || photo->height < TILE) return 0;
    xtrans_t *x = calloc(1, sizeof *x);
    if (!x) return 0;
    x->photo = *photo;
    size_t count = (size_t)photo->width * (size_t)photo->height;
    if (find_neighbors(x)) {
        x->sites = malloc(count * sizeof *x->sites);
        x->least = malloc(count * sizeof *x->least);
        x->most = malloc(count * sizeof *x->most);
        x->out = malloc(count * sizeof *x->out);
        x->cube_roots = malloc(65536 * sizeof *x->cube_roots);
    }
    if (!x->sites || !x->least || !x->most || !x->out || !x->cube_roots) {
        redroom_xtrans_close((uint64_t)(uintptr_t)x);
        return 0;
    }
    for (int i = 0; i < 65536; i++) {
        float v = (float)i / 65535.0f;
        x->cube_roots[i] = v > 0.008856f ? powf(v, 1.0f / 3.0f) : 7.787f * v + 16.0f / 116.0f;
    }
    return (uint64_t)(uintptr_t)x;
}

// The number of bands for `redroom_xtrans_balance`, which are also those of `redroom_xtrans_limit`.
uint32_t redroom_xtrans_bands(uint64_t handle) {
    const xtrans_t *x = (const xtrans_t *)(uintptr_t)handle;
    return (uint32_t)(x->photo.height / BAND + 1);
}

uint32_t redroom_xtrans_tiles(uint64_t handle) {
    const xtrans_t *x = (const xtrans_t *)(uintptr_t)handle;
    return (uint32_t)(steps(x->photo.width) * steps(x->photo.height));
}

// The first step, which can do all bands at once.
FAST void redroom_xtrans_balance(uint64_t handle, uint32_t band) {
    const xtrans_t *x = (const xtrans_t *)(uintptr_t)handle;
    const xtrans_photo_t *photo = &x->photo;
    for (int row = (int)band * BAND; row < lower(((int)band + 1) * BAND, photo->height); row++) {
        const uint16_t *restrict from = photo->sites + (size_t)row * photo->pitch;
        uint16_t *restrict to = x->sites + (size_t)row * (size_t)photo->width;
        int black[PATTERN];
        float scale[PATTERN];
        for (int p = 0; p < PATTERN; p++) {
            black[p] = photo->black[color_at(x, row, p)];
            scale[p] = photo->scale[color_at(x, row, p)];
        }
        for (int column = 0; column < photo->width; column += PATTERN) {
            for (int p = 0; p < lower(PATTERN, photo->width - column); p++) {
                to[column + p] = clip((int)((float)higher(from[column + p] - black[p], 0) * scale[p]));
            }
        }
    }
}

// The second step: limits green at red and blue sites to what the 6 green ones around have. Two of
// those sites that touch share their limits.
void redroom_xtrans_limit(uint64_t handle, uint32_t band) {
    const xtrans_t *x = (const xtrans_t *)(uintptr_t)handle;
    const int width = x->photo.width, height = x->photo.height;
    // Bands start at a row of lone green sites, since only the two rows after that depend on each other.
    const int from = band ? (int)band * BAND + x->lone_y : 2, to = lower(((int)band + 1) * BAND + x->lone_y, height - 2);
    for (int row = from; row < to; row++) {
        int least = 65535, most = 0;
        for (int column = 2; column < width - 2; column++) {
            if (color_at(x, row, column) == 1) {
                least = 65535;
                most = 0;
                continue;
            }
            const size_t at = (size_t)row * (size_t)width + (size_t)column;
            if (!most) {
                const offset_t *near = x->around[row % 3][column % 3];
                for (int i = 0; i < 6; i++) {
                    int value = x->sites[(ptrdiff_t)at + (ptrdiff_t)near[i].y * width + near[i].x];
                    least = lower(least, value);
                    most = higher(most, value);
                }
            }
            x->least[at] = (uint16_t)least;
            x->most[at] = (uint16_t)most;
            // The second and third row are done together, with one step down and one back up.
            int place = (row + 3 - x->lone_y) % 3;
            if (place == 1 && row < height - 3) {
                row++;
                column--;
            } else if (place == 2) {
                least = 65535;
                most = 0;
                column += 2;
                if (column < width - 3 && row > 2) row--;
            }
        }
    }
}

// The numbers of part `p` for the columns between two others.
INLINE range_t within(int p, int from, int to) { return (range_t){(from - p + 5) / 6 + 1, (to - p + 5) / 6 + 1}; }

// `part` moved so that it has the neighbors of part `p` that are `x` to the right.
#define BESIDE(parts, p, x) ((parts)[((p) + (x) + 12) % 6] + ((p) + (x) + 12) / 6 - 2)
#define ROW(y) (&t->rows[(y) & (SITE_ROWS - 1)])

typedef struct {
    const xtrans_t *x;
    tile_t *t;
    int top, left;
    // The size without the edge of the photo.
    int rows, columns;
} work_t;

INLINE int part_color(const work_t *w, int y, int p) { return color_at(w->x, w->top + y, w->left + p); }
INLINE bool is_lone_row(const work_t *w, int y) { return (w->top + y) % 3 == w->x->lone_y; }
INLINE bool is_lone_part(const work_t *w, int p) { return (w->left + p) % 3 == w->x->lone_x; }

INLINE void load_row(const work_t *w, int y) {
    const xtrans_t *x = w->x;
    tile_t *t = w->t;
    const int row = w->top + y, width = x->photo.width;
    if (row >= x->photo.height) return;
    memset(ROW(y), 0, sizeof *ROW(y));
    const ptrdiff_t line = (ptrdiff_t)row * width + w->left;
    for (int p = 0; p < PATTERN; p++) {
        const int color = part_color(w, y, p);
        const int from = p < PATTERN - EDGE ? 1 : 0, to = lower((width - w->left - p + 5) / 6 + 1, TILE / 6 + 3);
        uint16_t *site = ROW(y)->site[p], *least = ROW(y)->least[p], *most = ROW(y)->most[p];
        for (int k = from; k < to; k++) site[k] = x->sites[line + (k - 1) * 6 + p];
        for (int d = 0; d < DIRECTIONS; d++) memcpy(ROW(y)->rgb[d][color][p], site, sizeof(uint16_t[PART]));
        if (color == 1) continue;
        for (int k = 1; k < to; k++) {
            least[k] = x->least[line + (k - 1) * 6 + p];
            most[k] = x->most[line + (k - 1) * 6 + p];
        }
    }
}

// Green at red and blue sites, in four directions.
INLINE void fill_green(const work_t *w, int y) {
    tile_t *t = w->t;
    if (y < 0 || y >= w->rows) return;
    for (int p = 0; p < PATTERN; p++) {
        if (part_color(w, y, p) == 1) continue;
        const offset_t *near = w->x->around[(w->top + y) % 3][(w->left + p) % 3];
#define SITE(i, times) BESIDE(ROW(y + near[i].y * (times))->site, p, near[i].x * (times))
        const uint16_t *own = ROW(y)->site[p], *least = ROW(y)->least[p], *most = ROW(y)->most[p];
        const uint16_t *a = SITE(0, 1), *b = SITE(1, 1), *a2 = SITE(0, 2), *b2 = SITE(1, 2);
        const uint16_t *c = SITE(2, 1), *c_back = SITE(2, -1), *e = SITE(3, 1);
        const int flip = is_lone_row(w, y);
        const range_t range = within(p, 0, w->columns);
        uint16_t *out = ROW(y)->rgb[flip][1][p];
        EACH(k, range) out[k] = (uint16_t)higher(least[k], lower((174 * (b[k] + a[k]) - 46 * (b2[k] + a2[k])) >> 8, most[k]));
        out = ROW(y)->rgb[1 ^ flip][1][p];
        EACH(k, range) out[k] = (uint16_t)higher(least[k], lower((223 * e[k] + 33 * c[k] + 92 * (own[k] - c_back[k])) >> 8, most[k]));
        for (int i = 0; i < 2; i++) {
            const uint16_t *near1 = SITE(4 + i, 1), *back2 = SITE(4 + i, -2), *near3 = SITE(4 + i, 3), *back3 = SITE(4 + i, -3);
            out = ROW(y)->rgb[(2 + i) ^ flip][1][p];
            EACH(k, range) {
                int green = 164 * near1[k] + 92 * back2[k] + 33 * (2 * own[k] - near3[k] - back3[k]);
                out[k] = (uint16_t)higher(least[k], lower(green >> 8, most[k]));
            }
        }
#undef SITE
    }
}

// Red and blue at lone green sites, from both sides of a line. `difference` tells how unlike they are.
typedef struct { int colors[3]; float difference; } guess_t;
typedef struct { const uint16_t *green[4], *color[4]; int first; } line_t;

INLINE line_t line_of(const work_t *w, int d, int y, int p, int down) {
    tile_t *t = w->t;
    line_t line;
    line.first = part_color(w, y + down, p + !down);
    for (int i = 0; i < 4; i++) {
        const int far = (i & 1 ? -1 : 1) * (1 << (i >> 1));
        const part16_t *rgb = ROW(y + far * down)->rgb[d];
        line.green[i] = BESIDE(rgb[1], p, far * !down);
        line.color[i] = BESIDE(rgb[i < 2 ? line.first : 2 - line.first], p, far * !down);
    }
    return line;
}

INLINE guess_t guess_from(const line_t *line, const uint16_t *own, int k) {
    guess_t guess = {{0, 0, 0}, 0};
    for (int i = 0; i < 2; i++) {
        const int g1 = line->green[i * 2][k], g2 = line->green[i * 2 + 1][k];
        const int c1 = line->color[i * 2][k], c2 = line->color[i * 2 + 1][k];
        const int bend = 2 * own[k] - g1 - g2;
        guess.colors[i] = bend + c1 + c2;
        const float slope = (float)(g1 - g2 - c1 + c2);
        guess.difference += slope * slope + (float)bend * (float)bend;
    }
    return guess;
}

INLINE void fill_lone(const work_t *w, int y) {
    tile_t *t = w->t;
    if (y < 2 || y >= w->rows - 2 || !is_lone_row(w, y)) return;
    for (int p = 0; p < PATTERN; p++) {
        if (!is_lone_part(w, p)) continue;
        const range_t range = within(p, 2, w->columns - 2);
        for (int d = 0; d < DIRECTIONS; d++) {
            const line_t along = line_of(w, d, y, p, 0), down = line_of(w, d, y, p, 1);
            const uint16_t *own = ROW(y)->rgb[d][1][p];
            // The two lines start with different colors.
            uint16_t *a = ROW(y)->rgb[d][along.first][p], *b = ROW(y)->rgb[d][2 - along.first][p];
            if (d == 0) EACH(k, range) {
                const guess_t guess = guess_from(&along, own, k);
                a[k] = clip(guess.colors[0] >> 1);
                b[k] = clip(guess.colors[1] >> 1);
            } else if (d == 1) EACH(k, range) {
                const guess_t guess = guess_from(&down, own, k);
                a[k] = clip(guess.colors[1] >> 1);
                b[k] = clip(guess.colors[0] >> 1);
            } else EACH(k, range) {
                const guess_t first = guess_from(&along, own, k), second = guess_from(&down, own, k);
                const bool is_first = first.difference < second.difference;
                a[k] = clip((is_first ? first.colors[0] : second.colors[1]) >> 1);
                b[k] = clip((is_first ? first.colors[1] : second.colors[0]) >> 1);
            }
        }
    }
}

// Blue at red sites and red at blue sites.
INLINE void fill_opposite(const work_t *w, int y) {
    tile_t *t = w->t;
    if (y < 3 || y >= w->rows - 3) return;
    // The lone green sites are beside these in their own row, and above or below in the others.
    const int is_down = !is_lone_row(w, y);
    for (int p = 0; p < PATTERN; p++) {
        const int color = part_color(w, y, p);
        if (color == 1) continue;
        const range_t range = within(p, 3, w->columns - 3);
        for (int d = 0; d < DIRECTIONS; d++) {
#define PLANE(c, far, down) BESIDE(ROW(y + (far) * (down))->rgb[d][c], p, (far) * !(down))
            const uint16_t *own = ROW(y)->rgb[d][1][p];
            const uint16_t *g1 = PLANE(1, 1, is_down), *g2 = PLANE(1, -1, is_down);
            const uint16_t *c1 = PLANE(2 - color, 1, is_down), *c2 = PLANE(2 - color, -1, is_down);
            uint16_t *out = ROW(y)->rgb[d][2 - color][p];
            if (d > 1 || d == is_down) {
                EACH(k, range) out[k] = clip((c1[k] + c2[k] + 2 * own[k] - g1[k] - g2[k]) >> 1);
                continue;
            }
            const uint16_t *far_g1 = PLANE(1, 3, !is_down), *far_g2 = PLANE(1, -3, !is_down);
            const uint16_t *far_c1 = PLANE(2 - color, 3, !is_down), *far_c2 = PLANE(2 - color, -3, !is_down);
            EACH(k, range) {
                const int g = own[k];
                const int near_change = magnitude(g - g1[k]) + magnitude(g - g2[k]);
                const int far_change = magnitude(g - far_g1[k]) + magnitude(g - far_g2[k]);
                const int near_sum = c1[k] + c2[k] - g1[k] - g2[k], far_sum = far_c1[k] + far_c2[k] - far_g1[k] - far_g2[k];
                out[k] = clip((2 * g + (near_change < 2 * far_change ? near_sum : far_sum)) >> 1);
            }
#undef PLANE
        }
    }
}

// Red and blue at the blocks of 2 by 2 green sites.
INLINE void fill_blocks(const work_t *w, int y) {
    tile_t *t = w->t;
    if (y < 2 || y >= w->rows - 2 || is_lone_row(w, y)) return;
    for (int p = 0; p < PATTERN; p++) {
        if (is_lone_part(w, p)) continue;
        const range_t range = within(p, 2, w->columns - 2);
        const offset_t *near = w->x->around[(w->top + y) % 3][(w->left + p) % 3];
        for (int d = 0; d < DIRECTIONS; d++) {
            const offset_t a = near[d * 2], b = near[d * 2 + 1];
            const bool is_middle = a.y + b.y == 0 && a.x + b.x == 0;
            const uint16_t *own = ROW(y)->rgb[d][1][p];
            const uint16_t *green_a = BESIDE(ROW(y + a.y)->rgb[d][1], p, a.x), *green_b = BESIDE(ROW(y + b.y)->rgb[d][1], p, b.x);
            for (int c = 0; c < 3; c += 2) {
                const uint16_t *color_a = BESIDE(ROW(y + a.y)->rgb[d][c], p, a.x), *color_b = BESIDE(ROW(y + b.y)->rgb[d][c], p, b.x);
                uint16_t *out = ROW(y)->rgb[d][c][p];
                if (is_middle) EACH(k, range) out[k] = clip((2 * own[k] - green_a[k] - green_b[k] + color_a[k] + color_b[k]) >> 1);
                else EACH(k, range) out[k] = clip((3 * own[k] - 2 * green_a[k] - green_b[k] + 2 * color_a[k] + color_b[k]) / 3);
            }
        }
    }
}

INLINE void find_lab(const work_t *w, int y) {
    tile_t *t = w->t;
    if (y < 2 || y >= w->rows - 2) return;
    const float *roots = w->x->cube_roots;
    const float (*m)[3] = w->x->photo.camera_to_xyz;
    for (int d = 0; d < DIRECTIONS; d++) for (int p = 0; p < PATTERN; p++) {
        const range_t range = within(p, 2, w->columns - 2);
        const uint16_t *red = ROW(y)->rgb[d][0][p], *green = ROW(y)->rgb[d][1][p], *blue = ROW(y)->rgb[d][2][p];
        int32_t at[3][PART];
        float xyz[3][PART];
        for (int i = 0; i < 3; i++) {
            EACH(k, range) at[i][k] = clip((int)(0.5f + m[i][0] * red[k] + m[i][1] * green[k] + m[i][2] * blue[k]));
            for (int k = range.from; k < range.to; k++) xyz[i][k] = roots[at[i][k]];
        }
        int16_t *light = t->lab[y & (LAB_ROWS - 1)][d][0][p], *a = t->lab[y & (LAB_ROWS - 1)][d][1][p], *b = t->lab[y & (LAB_ROWS - 1)][d][2][p];
        EACH(k, range) light[k] = (int16_t)(int)(64 * (116 * xyz[1][k] - 16));
        EACH(k, range) a[k] = (int16_t)(int)(64 * 500 * (xyz[0][k] - xyz[1][k]));
        EACH(k, range) b[k] = (int16_t)(int)(64 * 200 * (xyz[1][k] - xyz[2][k]));
    }
}

// How much colors change along each direction.
INLINE void find_change(const work_t *w, int y) {
    static const offset_t ways[DIRECTIONS] = {{0, 1}, {1, 0}, {1, 1}, {1, -1}};
    tile_t *t = w->t;
    if (y < 3 || y >= w->rows - 3) return;
    for (int d = 0; d < DIRECTIONS; d++) for (int p = 0; p < PATTERN; p++) {
        const int16_t *own[3], *ahead[3], *back[3];
        for (int c = 0; c < 3; c++) {
            own[c] = t->lab[y & (LAB_ROWS - 1)][d][c][p];
            ahead[c] = BESIDE(t->lab[(y + ways[d].y) & (LAB_ROWS - 1)][d][c], p, ways[d].x);
            back[c] = BESIDE(t->lab[(y - ways[d].y) & (LAB_ROWS - 1)][d][c], p, -ways[d].x);
        }
        float *out = t->change[y & (CHANGE_ROWS - 1)][d][p];
        EACH(k, within(p, 3, w->columns - 3)) {
            const int g = 2 * own[0][k] - ahead[0][k] - back[0][k];
            const uint32_t light = (uint32_t)g;
            const uint32_t a = (uint32_t)(2 * own[1][k] - ahead[1][k] - back[1][k] + g * 500 / 232);
            const uint32_t b = (uint32_t)(2 * own[2][k] - ahead[2][k] - back[2][k] - g * 500 / 580);
            out[k] = (float)(int32_t)(light * light + a * a + b * b);
        }
    }
}

INLINE void count_calm(const work_t *w, int y) {
    tile_t *t = w->t;
    uint8_t (*calm)[PATTERN][PART] = t->calm[y & (CALM_ROWS - 1)];
    memset(calm, 0, sizeof t->calm[0]);
    if (y < 4 || y >= w->rows - 4) return;
    for (int p = 0; p < PATTERN; p++) {
        const range_t range = within(p, 4, w->columns - 4);
        const float *own[DIRECTIONS];
        for (int d = 0; d < DIRECTIONS; d++) own[d] = t->change[y & (CHANGE_ROWS - 1)][d][p];
        float limit[PART];
        EACH(k, range) {
            float least = FLT_MAX;
            for (int d = 0; d < DIRECTIONS; d++) least = least > own[d][k] ? own[d][k] : least;
            limit[k] = least * 8;
        }
        for (int d = 0; d < DIRECTIONS; d++) {
            const float *near[9];
            for (int i = 0; i < 9; i++) near[i] = BESIDE(t->change[(y + i / 3 - 1) & (CHANGE_ROWS - 1)][d], p, i % 3 - 1);
            uint8_t *out = calm[d][p];
            EACH(k, range) {
                int count = 0;
                for (int i = 0; i < 9; i++) count += near[i][k] <= limit[k];
                out[k] = (uint8_t)count;
            }
        }
    }
}

// The mean of the directions with the most calm pixels in 5 by 5.
INLINE void store_row(const work_t *w, int y, int first, int last) {
    tile_t *t = w->t;
    uint8_t sums[DIRECTIONS][PATTERN][PART];
    for (int d = 0; d < DIRECTIONS; d++) for (int p = 0; p < PATTERN; p++) {
        const uint8_t *calm[5];
        for (int i = 0; i < 5; i++) calm[i] = t->calm[(y + i - 2) & (CALM_ROWS - 1)][d][p];
        for (int k = 0; k < PART; k++) sums[d][p][k] = (uint8_t)(calm[0][k] + calm[1][k] + calm[2][k] + calm[3][k] + calm[4][k]);
    }
    uint16_t (*line)[3] = w->x->out + (size_t)(w->top + y) * (size_t)w->x->photo.width + w->left;
    for (int p = 0; p < PATTERN; p++) {
        const range_t range = within(p, first, last);
        const uint8_t *near[DIRECTIONS][5];
        const uint16_t *rgb[DIRECTIONS][3];
        for (int d = 0; d < DIRECTIONS; d++) {
            for (int i = 0; i < 5; i++) near[d][i] = BESIDE(sums[d], p, i - 2);
            for (int c = 0; c < 3; c++) rgb[d][c] = ROW(y)->rgb[d][c][p];
        }
        int32_t used[DIRECTIONS][PART];
        float count[PART];
        EACH(k, range) {
            int calm[DIRECTIONS], most = 0, total = 0;
            for (int d = 0; d < DIRECTIONS; d++) {
                calm[d] = near[d][0][k] + near[d][1][k] + near[d][2][k] + near[d][3][k] + near[d][4][k];
                most = higher(most, calm[d]);
            }
            most -= most >> 3;
            for (int d = 0; d < DIRECTIONS; d++) {
                used[d][k] = calm[d] >= most ? -1 : 0;
                total -= used[d][k];
            }
            count[k] = (float)total;
        }
        uint16_t means[3][PART];
        for (int c = 0; c < 3; c++) EACH(k, range) {
            int sum = 0;
            for (int d = 0; d < DIRECTIONS; d++) sum += rgb[d][c][k] & used[d][k];
            means[c][k] = (uint16_t)(int)((float)sum / count[k]);
        }
        for (int k = range.from; k < range.to; k++) for (int c = 0; c < 3; c++) line[(k - 1) * 6 + p][c] = means[c][k];
    }
}

// The third step, for one of `redroom_xtrans_tiles`.
FAST void redroom_xtrans_tile(uint64_t handle, uint32_t tile) {
    const xtrans_t *x = (const xtrans_t *)(uintptr_t)handle;
    const int across = steps(x->photo.width), top = (int)tile / across * TILE_STEP + EDGE, left = (int)tile % across * TILE_STEP + EDGE;
    const int height = x->photo.height - top, width = x->photo.width - left;
    tile_t *t = aligned_alloc(64, (sizeof(tile_t) + 63) / 64 * 64);
    // As Blood does when memory is short.
    if (!t) abort();
    const work_t w = {x, t, top, left, lower(TILE, height - EDGE), lower(TILE, width - EDGE)};
    const int first = lower(top, BORDER), last = (height < TILE + 4 ? height + 2 : w.rows) - BORDER;
    const int first_column = lower(left, BORDER), last_column = (width < TILE + 4 ? width + 2 : w.columns) - BORDER;
    for (int y = -EDGE; y < EDGE; y++) load_row(&w, y);
    // Each step needs rows that the one before it has done, so it is a few rows behind.
    for (int y = 0; y < last + 9; y++) {
        load_row(&w, y + EDGE);
        fill_green(&w, y);
        fill_lone(&w, y - 2);
        fill_opposite(&w, y - 3);
        fill_blocks(&w, y - 5);
        find_lab(&w, y - 5);
        find_change(&w, y - 6);
        count_calm(&w, y - 7);
        if (y - 9 >= first) store_row(&w, y - 9, first_column, last_column);
    }
    free(t);
}

// Colors near the edge of the photo are the mean of those beside them.
static void store_border(const xtrans_t *x, int row, int column) {
    int sums[3], counts[3] = {0, 0, 0};
    // Some corners don't have all colors that close.
    for (int reach = 1; !counts[0] || !counts[1] || !counts[2]; reach++) {
        memset(sums, 0, sizeof sums);
        memset(counts, 0, sizeof counts);
        for (int i = higher(row - reach, 0); i <= lower(row + reach, x->photo.height - 1); i++) {
            for (int j = higher(column - reach, 0); j <= lower(column + reach, x->photo.width - 1); j++) {
                const int color = color_at(x, i, j);
                sums[color] += x->sites[(size_t)i * (size_t)x->photo.width + (size_t)j];
                counts[color]++;
            }
        }
    }
    const size_t at = (size_t)row * (size_t)x->photo.width + (size_t)column;
    const int own = color_at(x, row, column);
    for (int c = 0; c < 3; c++) x->out[at][c] = c == own ? x->sites[at] : (uint16_t)(sums[c] / counts[c]);
}

// The last step, for one row of the crop. 1.0 is white.
void redroom_xtrans_row(uint64_t handle, uint32_t row, float *restrict out, size_t count) {
    const xtrans_t *x = (const xtrans_t *)(uintptr_t)handle;
    const int width = x->photo.width, y = x->photo.crop_top + (int)row;
    const bool is_border = y < BORDER || y >= x->photo.height - BORDER;
    for (int column = 0; column < width; column++) {
        if (!is_border && column == BORDER) column = width - BORDER;
        store_border(x, y, column);
    }
    const uint16_t *restrict from = x->out[(size_t)y * (size_t)width + (size_t)x->photo.crop_left];
    for (size_t i = 0; i < count; i++) out[i] = (float)from[i] * (1.0f / 65535.0f);
}
