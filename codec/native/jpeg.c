// JPEG, through libjpeg-turbo.
#include "blob.h"

#if __has_include(<turbojpeg.h>) && __has_include(<jpeglib.h>)
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>
#include <turbojpeg.h>
#if defined(__ELF__)
#pragma comment(lib, "jpeg")
#pragma comment(lib, "turbojpeg")
#endif

// Reads the size, and whether the file has four inks. Returns false if it isn't a JPEG that this
// can decode.
int32_t redroom_jpeg_inspect(const uint8_t *data, size_t length, uint32_t *width, uint32_t *height, uint32_t *is_cmyk) {
    tjhandle jpeg = tj3Init(TJINIT_DECOMPRESS);
    if (!jpeg) return 0;
    int ok = tj3DecompressHeader(jpeg, data, length) == 0 && tj3Get(jpeg, TJPARAM_PRECISION) == 8;
    if (ok) {
        int space = tj3Get(jpeg, TJPARAM_COLORSPACE);
        *width = (uint32_t)tj3Get(jpeg, TJPARAM_JPEGWIDTH);
        *height = (uint32_t)tj3Get(jpeg, TJPARAM_JPEGHEIGHT);
        *is_cmyk = space == TJCS_CMYK || space == TJCS_YCCK;
    }
    tj3Destroy(jpeg);
    return ok;
}

// Decodes at `eighths` of the size, as RGBA or CMYK. `out` has four bytes for each pixel of the
// scaled size, which rounds up. A file that ends early keeps what was read.
int32_t redroom_jpeg_decode(const uint8_t *data, size_t length, uint32_t eighths, uint8_t *out, size_t out_length) {
    tjhandle jpeg = tj3Init(TJINIT_DECOMPRESS);
    if (!jpeg) return 0;
    int ok = tj3DecompressHeader(jpeg, data, length) == 0;
    if (ok) {
        tjscalingfactor scale = {(int)eighths, 8};
        for (int by = 2; by <= 8; by *= 2) if (eighths % (unsigned)by == 0 && 8 % by == 0) scale = (tjscalingfactor){(int)eighths / by, 8 / by};
        int space = tj3Get(jpeg, TJPARAM_COLORSPACE);
        int format = space == TJCS_CMYK || space == TJCS_YCCK ? TJPF_CMYK : TJPF_RGBA;
        size_t width = (size_t)TJSCALED(tj3Get(jpeg, TJPARAM_JPEGWIDTH), scale);
        size_t height = (size_t)TJSCALED(tj3Get(jpeg, TJPARAM_JPEGHEIGHT), scale);
        ok = tj3SetScalingFactor(jpeg, scale) == 0 && out_length >= width * height * 4;
        if (ok && tj3Decompress8(jpeg, data, length, out, (int)width * 4, format) != 0) ok = tj3GetErrorCode(jpeg) == TJERR_WARNING;
    }
    tj3Destroy(jpeg);
    return ok;
}

// Encodes RGBA without alpha, on many threads. The steps are `open`, `strip` for each strip, `plan`,
// `code` for each strip, and `join`.
//
// Strips are JPEGs of their own at first. The codes that suit all of them come from counting, so
// `code` writes each strip again with those. A JPEG may start over at set places, with a marker, and
// that's where the strips meet.
enum { TABLES = 4, SYMBOLS = 256, MAX_CODE = 16, STRIP_PIXELS = 1 << 19, MAX_RESTART = 65535 };

// Bytes that grow while libjpeg writes them.
typedef struct {
    uint8_t *data;
    size_t size;
} bytes_t;

typedef struct {
    bytes_t plain, coded;
    // How often each table needs each symbol: the two for brightness, then the two for color.
    uint32_t counts[TABLES][SYMBOLS];
} strip_t;

typedef struct {
    uint32_t width, height, quality;
    // The size of the blocks that a JPEG is made of, in pixels, and the rows of a strip.
    uint32_t block_width, block_height, rows;
    uint32_t count;
    JHUFF_TBL tables[TABLES];
    strip_t strips[];
} encoder_t;

typedef struct {
    struct jpeg_error_mgr base;
    jmp_buf failed;
} failure_t;

static void on_failure(j_common_ptr jpeg) { longjmp(((failure_t *)jpeg->err)->failed, 1); }
static void ignore(j_common_ptr jpeg) {}

static struct jpeg_error_mgr *failure_manager(failure_t *failure) {
    jpeg_std_error(&failure->base);
    failure->base.error_exit = on_failure;
    failure->base.output_message = ignore;
    return &failure->base;
}

// Keeps `out` right at all times, so that it can be freed after a failure. The one of libjpeg only
// tells where the bytes are once it's done.
typedef struct {
    struct jpeg_destination_mgr base;
    bytes_t *out;
} destination_t;

static boolean grow_output(j_compress_ptr jpeg) {
    bytes_t *out = ((destination_t *)jpeg->dest)->out;
    const size_t added = out->size ? out->size : 65536;
    uint8_t *grown = realloc(out->data, out->size + added);
    if (!grown) on_failure((j_common_ptr)jpeg);
    out->data = grown;
    jpeg->dest->next_output_byte = grown + out->size;
    jpeg->dest->free_in_buffer = added;
    out->size += added;
    return TRUE;
}

static void start_output(j_compress_ptr jpeg) { grow_output(jpeg); }
static void finish_output(j_compress_ptr jpeg) { ((destination_t *)jpeg->dest)->out->size -= jpeg->dest->free_in_buffer; }

// `out` has to be empty.
static void write_to(j_compress_ptr jpeg, destination_t *destination, bytes_t *out) {
    *destination = (destination_t){{.init_destination = start_output, .empty_output_buffer = grow_output, .term_destination = finish_output}, out};
    jpeg->dest = &destination->base;
}

static uint32_t strip_rows(const encoder_t *e, uint32_t index) {
    uint32_t left = e->height - index * e->rows;
    return left < e->rows ? left : e->rows;
}

uint64_t redroom_jpeg_encoder_open(uint32_t width, uint32_t height, uint32_t quality) {
    if (width == 0 || height == 0 || width > 65500 || height > 65500) return 0;
    // Colors at full resolution, except where the person asked for a small file.
    uint32_t block_width = quality >= 80 ? 8 : 16, block_height = quality >= 60 ? 8 : 16;
    uint32_t across = (width + block_width - 1) / block_width, down = STRIP_PIXELS / (across * block_width * block_height) + 1;
    if (down * across > MAX_RESTART) down = MAX_RESTART / across;
    uint32_t rows = down * block_height, count = (height + rows - 1) / rows;
    encoder_t *e = calloc(1, sizeof *e + count * sizeof(strip_t));
    if (!e) return 0;
    e->width = width;
    e->height = height;
    e->quality = quality;
    e->block_width = block_width;
    e->block_height = block_height;
    e->rows = rows;
    e->count = count;
    return (uint64_t)(uintptr_t)e;
}

void redroom_jpeg_encoder_close(uint64_t handle) {
    encoder_t *e = (encoder_t *)(uintptr_t)handle;
    for (uint32_t i = 0; i < e->count; i++) {
        free(e->strips[i].plain.data);
        free(e->strips[i].coded.data);
    }
    free(e);
}

uint32_t redroom_jpeg_encoder_strips(uint64_t handle) { return ((encoder_t *)(uintptr_t)handle)->count; }

// Counts the symbols of a block. `before` is the first number of the last block with this color.
static void count_block(const JCOEF *block, int before, uint32_t *first, uint32_t *rest) {
    static const uint8_t order[63] = {
        1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35,
        42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
    };
    int change = abs(block[0] - before);
    first[change ? 32 - __builtin_clz((unsigned)change) : 0]++;
    int zeros = 0;
    for (int i = 0; i < 63; i++) {
        int value = abs(block[order[i]]);
        if (value == 0) {
            zeros++;
            continue;
        }
        for (; zeros > 15; zeros -= 16) rest[0xf0]++;
        rest[zeros << 4 | (32 - __builtin_clz((unsigned)value))]++;
        zeros = 0;
    }
    if (zeros) rest[0]++;
}

static void count_strip(j_decompress_ptr jpeg, jvirt_barray_ptr *blocks, strip_t *strip) {
    for (int c = 0; c < jpeg->num_components; c++) {
        const jpeg_component_info *part = &jpeg->comp_info[c];
        uint32_t *first = strip->counts[c ? 2 : 0], *rest = strip->counts[c ? 3 : 1];
        const JDIMENSION across = (JDIMENSION)part->h_samp_factor, down = (JDIMENSION)part->v_samp_factor;
        int before = 0;
        for (JDIMENSION y = 0; y < part->height_in_blocks; y += down) {
            JBLOCKARRAY rows = jpeg->mem->access_virt_barray((j_common_ptr)jpeg, blocks[c], y, down, FALSE);
            for (JDIMENSION left = 0; left < part->width_in_blocks; left += across) {
                for (JDIMENSION i = 0; i < down && y + i < part->height_in_blocks; i++) for (JDIMENSION x = left; x < left + across && x < part->width_in_blocks; x++) {
                    count_block(rows[i][x], before, first, rest);
                    before = rows[i][x][0];
                }
            }
        }
        // Empty blocks that fill up the edges.
        first[0]++;
        rest[0]++;
    }
}

int32_t redroom_jpeg_encoder_strip(uint64_t handle, const uint8_t *pixels, size_t length, uint32_t index) {
    encoder_t *e = (encoder_t *)(uintptr_t)handle;
    if (length < (size_t)e->width * e->height * 4 || index >= e->count) return 0;
    strip_t *strip = &e->strips[index];
    struct jpeg_compress_struct to = {0};
    struct jpeg_decompress_struct from = {0};
    failure_t failure;
    destination_t destination;
    to.err = from.err = failure_manager(&failure);
    if (setjmp(failure.failed)) {
        jpeg_destroy_compress(&to);
        jpeg_destroy_decompress(&from);
        return 0;
    }
    jpeg_create_compress(&to);
    write_to(&to, &destination, &strip->plain);
    to.image_width = e->width;
    to.image_height = strip_rows(e, index);
    to.input_components = 4;
    to.in_color_space = JCS_EXT_RGBX;
    jpeg_set_defaults(&to);
    jpeg_set_quality(&to, (int)e->quality, TRUE);
    to.comp_info[0].h_samp_factor = (int)e->block_width / 8;
    to.comp_info[0].v_samp_factor = (int)e->block_height / 8;
    jpeg_start_compress(&to, TRUE);
    const uint8_t *line = pixels + (size_t)index * e->rows * e->width * 4;
    while (to.next_scanline < to.image_height) {
        JSAMPROW row = (JSAMPROW)(line + (size_t)to.next_scanline * e->width * 4);
        jpeg_write_scanlines(&to, &row, 1);
    }
    jpeg_finish_compress(&to);
    jpeg_destroy_compress(&to);

    jpeg_create_decompress(&from);
    jpeg_mem_src(&from, strip->plain.data, strip->plain.size);
    jpeg_read_header(&from, TRUE);
    count_strip(&from, jpeg_read_coefficients(&from), strip);
    jpeg_destroy_decompress(&from);
    return 1;
}

// The shortest codes for symbols that are needed this often, as the JPEG standard makes them.
static void plan_codes(const uint32_t *counts, JHUFF_TBL *out) {
    // One more symbol takes the code of only ones, which isn't allowed.
    enum { ALL = SYMBOLS + 1 };
    uint64_t weights[ALL];
    int lengths[ALL] = {0}, next[ALL], per_length[ALL] = {0};
    for (int i = 0; i < SYMBOLS; i++) weights[i] = counts[i];
    weights[SYMBOLS] = 1;
    memset(next, -1, sizeof next);
    for (;;) {
        // The two rarest groups become one, which makes their codes one longer.
        int rarest = -1, second = -1;
        for (int i = 0; i < ALL; i++) {
            if (!weights[i]) continue;
            if (rarest < 0 || weights[i] <= weights[rarest]) {
                second = rarest;
                rarest = i;
            } else if (second < 0 || weights[i] <= weights[second]) {
                second = i;
            }
        }
        if (second < 0) break;
        weights[second] += weights[rarest];
        weights[rarest] = 0;
        int last = second;
        for (;; last = next[last]) {
            lengths[last]++;
            if (next[last] < 0) break;
        }
        next[last] = rarest;
        for (int i = rarest; i >= 0; i = next[i]) lengths[i]++;
    }
    for (int i = 0; i < ALL; i++) per_length[lengths[i]]++;
    per_length[0] = 0;
    // Codes that are too long move up in pairs, and a shorter one makes room for them.
    for (int length = ALL - 1; length > MAX_CODE; length--) {
        while (per_length[length] > 0) {
            int shorter = length - 2;
            while (per_length[shorter] == 0) shorter--;
            per_length[length] -= 2;
            per_length[length - 1]++;
            per_length[shorter + 1] += 2;
            per_length[shorter]--;
        }
    }
    int longest = MAX_CODE;
    while (per_length[longest] == 0) longest--;
    per_length[longest]--;

    memset(out, 0, sizeof *out);
    for (int length = 1; length <= MAX_CODE; length++) out->bits[length] = (UINT8)per_length[length];
    int count = 0;
    for (int length = 1; length < ALL; length++) for (int i = 0; i < SYMBOLS; i++) if (lengths[i] == length) out->huffval[count++] = (UINT8)i;
}

void redroom_jpeg_encoder_plan(uint64_t handle) {
    encoder_t *e = (encoder_t *)(uintptr_t)handle;
    for (int table = 0; table < TABLES; table++) {
        uint32_t *counts = e->strips[0].counts[table];
        for (uint32_t i = 1; i < e->count; i++) for (int k = 0; k < SYMBOLS; k++) counts[k] += e->strips[i].counts[table][k];
        plan_codes(counts, &e->tables[table]);
    }
}

int32_t redroom_jpeg_encoder_code(uint64_t handle, uint32_t index) {
    encoder_t *e = (encoder_t *)(uintptr_t)handle;
    strip_t *strip = &e->strips[index];
    struct jpeg_compress_struct to = {0};
    struct jpeg_decompress_struct from = {0};
    failure_t failure;
    destination_t destination;
    to.err = from.err = failure_manager(&failure);
    if (setjmp(failure.failed)) {
        jpeg_destroy_compress(&to);
        jpeg_destroy_decompress(&from);
        return 0;
    }
    jpeg_create_decompress(&from);
    jpeg_mem_src(&from, strip->plain.data, strip->plain.size);
    jpeg_read_header(&from, TRUE);
    jvirt_barray_ptr *blocks = jpeg_read_coefficients(&from);
    jpeg_create_compress(&to);
    write_to(&to, &destination, &strip->coded);
    jpeg_copy_critical_parameters(&from, &to);
    for (int i = 0; i < TABLES; i++) {
        JHUFF_TBL **table = i % 2 ? &to.ac_huff_tbl_ptrs[i / 2] : &to.dc_huff_tbl_ptrs[i / 2];
        if (!*table) *table = jpeg_alloc_huff_table((j_common_ptr)&to);
        **table = e->tables[i];
    }
    jpeg_write_coefficients(&to, blocks);
    jpeg_finish_compress(&to);
    jpeg_destroy_compress(&to);
    jpeg_destroy_decompress(&from);
    return 1;
}

// Where the segment with this marker starts in a JPEG that libjpeg wrote, or 0.
static size_t find_segment(const strip_t *strip, uint8_t marker) {
    for (size_t at = 2; at + 4 <= strip->coded.size; at += 2 + (size_t)(strip->coded.data[at + 2] << 8 | strip->coded.data[at + 3])) if (strip->coded.data[at + 1] == marker) return at;
    return 0;
}

// Returns a blob.
uint64_t redroom_jpeg_encoder_join(uint64_t handle) {
    encoder_t *e = (encoder_t *)(uintptr_t)handle;
    size_t total = 0;
    for (uint32_t i = 0; i < e->count; i++) total += e->strips[i].coded.size + 2;
    const size_t frame = find_segment(&e->strips[0], 0xc0), first_scan = find_segment(&e->strips[0], 0xda);
    uint8_t *out = malloc(total + 6);
    if (!out || !frame || !first_scan) {
        free(out);
        return 0;
    }
    size_t at = 0;
    for (uint32_t i = 0; i < e->count; i++) {
        const strip_t *strip = &e->strips[i];
        const size_t scan = find_segment(strip, 0xda), start = scan + 2 + (size_t)(strip->coded.data[scan + 2] << 8 | strip->coded.data[scan + 3]);
        if (i == 0) {
            memcpy(out, strip->coded.data, first_scan);
            // The height of the whole picture.
            out[frame + 5] = (uint8_t)(e->height >> 8);
            out[frame + 6] = (uint8_t)e->height;
            at = first_scan;
            if (e->count > 1) {
                const uint32_t blocks = (e->width + e->block_width - 1) / e->block_width * (e->rows / e->block_height);
                memcpy(out + at, (uint8_t[]){0xff, 0xdd, 0, 4, (uint8_t)(blocks >> 8), (uint8_t)blocks}, 6);
                at += 6;
            }
            memcpy(out + at, strip->coded.data + first_scan, start - first_scan);
            at += start - first_scan;
        } else {
            out[at++] = 0xff;
            out[at++] = (uint8_t)(0xd0 + (i - 1) % 8);
        }
        // Without the marker at the end.
        memcpy(out + at, strip->coded.data + start, strip->coded.size - 2 - start);
        at += strip->coded.size - 2 - start;
    }
    out[at++] = 0xff;
    out[at++] = 0xd9;
    uint64_t blob = blob_from(out, at);
    free(out);
    return blob;
}

#else
int32_t redroom_jpeg_inspect(const uint8_t *data, size_t length, uint32_t *width, uint32_t *height, uint32_t *is_cmyk) { return 0; }
int32_t redroom_jpeg_decode(const uint8_t *data, size_t length, uint32_t eighths, uint8_t *out, size_t out_length) { return 0; }
uint64_t redroom_jpeg_encoder_open(uint32_t width, uint32_t height, uint32_t quality) { return 0; }
void redroom_jpeg_encoder_close(uint64_t handle) {}
uint32_t redroom_jpeg_encoder_strips(uint64_t handle) { return 0; }
int32_t redroom_jpeg_encoder_strip(uint64_t handle, const uint8_t *pixels, size_t length, uint32_t index) { return 0; }
void redroom_jpeg_encoder_plan(uint64_t handle) {}
int32_t redroom_jpeg_encoder_code(uint64_t handle, uint32_t index) { return 0; }
uint64_t redroom_jpeg_encoder_join(uint64_t handle) { return 0; }
#endif
