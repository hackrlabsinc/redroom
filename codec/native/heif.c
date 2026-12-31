// HEIC, HEIF and AVIF, through libheif. It turns and flips pictures as the file says, so what
// comes out is upright.
#include "blob.h"

// Keeps colors the same as those of libheif, on every processor.
#pragma STDC FP_CONTRACT OFF

#if __has_include(<libheif/heif.h>)
#include <libheif/heif.h>
#include <math.h>
#if defined(__ELF__)
#pragma comment(lib, "heif")
#endif

typedef struct {
    heif_context *context;
    heif_image_handle *image;
    // After `redroom_heif_decode`: either RGBA, or brightness and two colors in planes.
    heif_image *pixels;
    uint32_t width, height;
    int bits;
    const uint8_t *planes[3];
    size_t strides[3];
    int colors_across, colors_down;
    // How much of the colors to add for red, green and blue.
    float red_cr, green_cb, green_cr, blue_cb;
    bool is_planar, is_full_range;
} redroom_heif_t;

typedef struct {
    uint32_t width, height;
    uint32_t bits;
    uint32_t has_alpha;
    // As in ITU-T H.273, or 2 for unknown.
    uint32_t primaries, transfer;
} redroom_heif_info_t;

// Pictures that are made of tiles, as from phones, decode this many of them at once.
enum { TILES_AT_ONCE = 16, THREADS_PER_TILE = 2 };

static bool is_ok(heif_error error) { return error.code == heif_error_Ok; }

// `data` must outlive the handle.
uint64_t redroom_heif_open(const uint8_t *data, size_t length) {
    redroom_heif_t *heif = calloc(1, sizeof *heif);
    if (!heif) return 0;
    heif->context = heif_context_alloc();
    if (heif->context && is_ok(heif_context_read_from_memory_without_copy(heif->context, data, length, nullptr))
        && is_ok(heif_context_get_primary_image_handle(heif->context, &heif->image))) return (uint64_t)(uintptr_t)heif;
    heif_context_free(heif->context);
    free(heif);
    return 0;
}

void redroom_heif_close(uint64_t handle) {
    redroom_heif_t *heif = (redroom_heif_t *)(uintptr_t)handle;
    heif_image_release(heif->pixels);
    heif_image_handle_release(heif->image);
    heif_context_free(heif->context);
    free(heif);
}

void redroom_heif_info(uint64_t handle, redroom_heif_info_t *out) {
    const heif_image_handle *image = ((redroom_heif_t *)(uintptr_t)handle)->image;
    int bits = heif_image_handle_get_luma_bits_per_pixel(image);
    *out = (redroom_heif_info_t){
        (uint32_t)heif_image_handle_get_width(image), (uint32_t)heif_image_handle_get_height(image),
        bits > 0 ? (uint32_t)bits : 8, heif_image_handle_has_alpha_channel(image) != 0, 2, 2,
    };
    heif_color_profile_nclx *nclx = nullptr;
    if (is_ok(heif_image_handle_get_nclx_color_profile(image, &nclx)) && nclx) {
        out->primaries = nclx->color_primaries;
        out->transfer = nclx->transfer_characteristics;
        heif_nclx_color_profile_free(nclx);
    }
}

// Switches to the smallest thumbnail in the file whose longest side is at least `longest`.
void redroom_heif_use_thumbnail(uint64_t handle, uint32_t longest) {
    redroom_heif_t *heif = (redroom_heif_t *)(uintptr_t)handle;
    heif_item_id ids[16];
    int count = heif_image_handle_get_list_of_thumbnail_IDs(heif->image, ids, 16);
    heif_image_handle *best = nullptr;
    uint32_t best_side = UINT32_MAX;
    for (int i = 0; i < count; i++) {
        heif_image_handle *thumbnail = nullptr;
        if (!is_ok(heif_image_handle_get_thumbnail(heif->image, ids[i], &thumbnail))) continue;
        int width = heif_image_handle_get_width(thumbnail), height = heif_image_handle_get_height(thumbnail);
        uint32_t side = (uint32_t)(width > height ? width : height);
        // One that lies the other way isn't turned like the picture is.
        bool lies_the_same = (width > height) == (heif_image_handle_get_width(heif->image) > heif_image_handle_get_height(heif->image));
        if (side >= longest && side < best_side && lies_the_same) {
            heif_image_handle_release(best);
            best = thumbnail;
            best_side = side;
        } else {
            heif_image_handle_release(thumbnail);
        }
    }
    if (best) {
        heif_image_handle_release(heif->image);
        heif->image = best;
    }
}

// Whether `redroom_heif_row` can read pictures with this matrix, as in ITU-T H.273. Sets what it needs.
static bool use_matrix(redroom_heif_t *heif, int matrix) {
    float red, blue;
    switch (matrix) {
        case 1: red = 0.2126f, blue = 0.0722f; break;
        case 5: case 6: red = 0.299f, blue = 0.114f; break;
        case 9: red = 0.2627f, blue = 0.0593f; break;
        case 2:
            heif->red_cr = 1.402f, heif->green_cb = -0.344136f, heif->green_cr = -0.714136f, heif->blue_cb = 1.772f;
            return true;
        default: return false;
    }
    heif->red_cr = 2 * (1 - red);
    heif->green_cb = 2 * blue * (1 - blue) / (blue + red - 1);
    heif->green_cr = 2 * red * (1 - red) / (blue + red - 1);
    heif->blue_cb = 2 * (1 - blue);
    return true;
}

static heif_image *decode_as(redroom_heif_t *heif, heif_colorspace space, heif_chroma chroma) {
    heif_decoding_options *options = heif_decoding_options_alloc();
#if LIBHEIF_HAVE_VERSION(1, 23, 0)
    // Sony's files say the wrong range of brightness.
    if (options && options->version >= 9) options->autocorrect_broken_input = 1;
#endif
#if LIBHEIF_HAVE_VERSION(1, 21, 0)
    heif_image_tiling tiling = {0};
    if (options && options->version >= 8 && is_ok(heif_image_handle_get_image_tiling(heif->image, 1, &tiling)) && tiling.num_columns * tiling.num_rows > 1) {
        options->num_codec_threads = THREADS_PER_TILE;
    }
#endif
#if LIBHEIF_HAVE_VERSION(1, 23, 0)
    // Otherwise planes become those of sRGB, through RGB and back.
    if (options && options->version >= 10) options->output_image_nclx_profile_passthrough = space == heif_colorspace_undefined;
#endif
    heif_image *image = nullptr;
    heif_error error = heif_decode_image(heif->image, &image, space, chroma, options);
    heif_decoding_options_free(options);
    return is_ok(error) ? image : nullptr;
}

// Decodes without turning colors into RGB, which libheif does on one thread. Returns false if the
// file is one of the rare kinds that need libheif for that.
static bool decode_planes(redroom_heif_t *heif) {
#if !LIBHEIF_HAVE_VERSION(1, 23, 0)
    // It would change the colors of planes, see `decode_as`.
    return false;
#endif
    heif_colorspace space = heif_colorspace_undefined;
    heif_chroma chroma = heif_chroma_undefined;
    if (heif_image_handle_has_alpha_channel(heif->image) || !is_ok(heif_image_handle_get_preferred_decoding_colorspace(heif->image, &space, &chroma))
        || space != heif_colorspace_YCbCr) return false;
    heif_color_profile_nclx *nclx = nullptr;
    bool is_known = !is_ok(heif_image_handle_get_nclx_color_profile(heif->image, &nclx)) || !nclx || use_matrix(heif, nclx->matrix_coefficients);
    heif_nclx_color_profile_free(nclx);
    heif_image *image = is_known ? decode_as(heif, heif_colorspace_undefined, heif_chroma_undefined) : nullptr;
    if (!image) return false;

    nclx = nullptr;
    int matrix = 2;
    heif->is_full_range = true;
    if (is_ok(heif_image_get_nclx_color_profile(image, &nclx)) && nclx) {
        matrix = nclx->matrix_coefficients;
        heif->is_full_range = nclx->full_range_flag;
        heif_nclx_color_profile_free(nclx);
    }
    chroma = heif_image_get_chroma_format(image);
    heif->colors_across = chroma == heif_chroma_444 ? 1 : 2;
    heif->colors_down = chroma == heif_chroma_420 ? 2 : 1;
    bool fits = use_matrix(heif, matrix) && heif_image_get_colorspace(image) == heif_colorspace_YCbCr
        && (chroma == heif_chroma_420 || chroma == heif_chroma_422 || chroma == heif_chroma_444) && heif->bits >= 8 && heif->bits <= 16;
    static const heif_channel channels[3] = {heif_channel_Y, heif_channel_Cb, heif_channel_Cr};
    for (int i = 0; i < 3 && fits; i++) {
        uint32_t across = i ? (uint32_t)heif->colors_across : 1, down = i ? (uint32_t)heif->colors_down : 1;
        heif->planes[i] = heif_image_get_plane_readonly2(image, channels[i], &heif->strides[i]);
        fits = heif->planes[i] && heif_image_get_bits_per_pixel_range(image, channels[i]) == heif->bits
            && heif_image_get_width(image, channels[i]) == (int)((heif->width + across - 1) / across)
            && heif_image_get_height(image, channels[i]) == (int)((heif->height + down - 1) / down);
    }
    if (!fits) {
        heif_image_release(image);
        return false;
    }
    heif->pixels = image;
    return true;
}

int32_t redroom_heif_decode(uint64_t handle) {
    redroom_heif_t *heif = (redroom_heif_t *)(uintptr_t)handle;
    heif->bits = heif_image_handle_get_luma_bits_per_pixel(heif->image);
    heif->width = (uint32_t)heif_image_handle_get_width(heif->image);
    heif->height = (uint32_t)heif_image_handle_get_height(heif->image);
    heif_context_set_max_decoding_threads(heif->context, TILES_AT_ONCE);
    heif->is_planar = decode_planes(heif);
    if (heif->is_planar) return 1;
    heif->pixels = decode_as(heif, heif_colorspace_RGB, heif->bits > 8 ? heif_chroma_interleaved_RRGGBBAA_LE : heif_chroma_interleaved_RGBA);
    if (!heif->pixels) return 0;
    heif->planes[0] = heif_image_get_plane_readonly2(heif->pixels, heif_channel_interleaved, &heif->strides[0]);
    return heif->planes[0] && heif_image_get_width(heif->pixels, heif_channel_interleaved) == (int)heif->width
        && heif_image_get_height(heif->pixels, heif_channel_interleaved) == (int)heif->height;
}

static int32_t clamp(int32_t x, int32_t highest) { return x < 0 ? 0 : x > highest ? highest : x; }

enum { SPAN = 256 };

// Reads `count` numbers from `left` on, each `across` times.
static void read_span(const redroom_heif_t *heif, int plane, uint32_t row, uint32_t left, uint32_t count, int across, int32_t middle, int32_t *out) {
    const uint8_t *line = heif->planes[plane] + row * heif->strides[plane];
    const uint16_t *deep = (const uint16_t *)line;
    const int shift = across - 1;
    line += left >> shift;
    deep += left >> shift;
    if (heif->bits > 8) for (uint32_t x = 0; x < count; x++) out[x] = deep[x >> shift] - middle;
    else for (uint32_t x = 0; x < count; x++) out[x] = line[x >> shift] - middle;
}

// Gives a row of the decoded picture as RGBA with 16 bits each, which reach `(1 << bits) - 1`.
void redroom_heif_row(uint64_t handle, uint32_t row, uint16_t *out, size_t length) {
    const redroom_heif_t *heif = (const redroom_heif_t *)(uintptr_t)handle;
    if (row >= heif->height || length < (size_t)heif->width * 4) return;
    if (!heif->is_planar) {
        const uint8_t *line = heif->planes[0] + row * heif->strides[0];
        if (heif->bits > 8) memcpy(out, line, (size_t)heif->width * 8);
        else for (size_t x = 0; x < (size_t)heif->width * 4; x++) out[x] = line[x];
        return;
    }
    const int32_t highest = (1 << heif->bits) - 1, middle = 1 << (heif->bits - 1);
    // libheif rounds these pictures in another way, and they should look the same in all programs.
    const bool is_whole = heif->bits == 8 && heif->is_full_range && heif->colors_down == 2;
    const int32_t whole_red = (int32_t)lroundf(256 * heif->red_cr), whole_green_cb = (int32_t)lroundf(256 * heif->green_cb);
    const int32_t whole_green_cr = (int32_t)lroundf(256 * heif->green_cr), whole_blue = (int32_t)lroundf(256 * heif->blue_cb);
    const float red_cr = heif->red_cr, green_cb = heif->green_cb, green_cr = heif->green_cr, blue_cb = heif->blue_cb;
    const float darkest = heif->is_full_range ? 0 : (float)(16 << (heif->bits - 8));
    const float light_scale = heif->is_full_range ? 1 : 1.1689f, color_scale = heif->is_full_range ? 1 : 1.1429f;
    const uint32_t color_row = row / (uint32_t)heif->colors_down;
    for (uint32_t left = 0; left < heif->width; left += SPAN) {
        int32_t light[SPAN], cb[SPAN], cr[SPAN];
        const uint32_t count = heif->width - left < SPAN ? heif->width - left : SPAN;
        read_span(heif, 0, row, left, count, 1, 0, light);
        read_span(heif, 1, color_row, left, count, heif->colors_across, middle, cb);
        read_span(heif, 2, color_row, left, count, heif->colors_across, middle, cr);
        uint16_t *to = out + (size_t)left * 4;
        if (is_whole) {
            for (uint32_t x = 0; x < count; x++) {
                to[x * 4] = (uint16_t)clamp(light[x] + ((whole_red * cr[x] + 128) >> 8), highest);
                to[x * 4 + 1] = (uint16_t)clamp(light[x] + ((whole_green_cb * cb[x] + whole_green_cr * cr[x] + 128) >> 8), highest);
                to[x * 4 + 2] = (uint16_t)clamp(light[x] + ((whole_blue * cb[x] + 128) >> 8), highest);
                to[x * 4 + 3] = (uint16_t)highest;
            }
            continue;
        }
        for (uint32_t x = 0; x < count; x++) {
            const float y = ((float)light[x] - darkest) * light_scale, b = (float)cb[x] * color_scale, r = (float)cr[x] * color_scale;
            to[x * 4] = (uint16_t)clamp((int32_t)(y + red_cr * r + 0.5f), highest);
            to[x * 4 + 1] = (uint16_t)clamp((int32_t)(y + green_cb * b + green_cr * r + 0.5f), highest);
            to[x * 4 + 2] = (uint16_t)clamp((int32_t)(y + blue_cb * b + 0.5f), highest);
            to[x * 4 + 3] = (uint16_t)highest;
        }
    }
}

enum { PART_ICC, PART_EXIF, PART_XMP };

// Returns a blob, or 0 if the file doesn't have that part.
uint64_t redroom_heif_part(uint64_t handle, uint32_t which) {
    const heif_image_handle *image = ((redroom_heif_t *)(uintptr_t)handle)->image;
    uint64_t blob = 0;
    if (which == PART_ICC) {
        size_t size = heif_image_handle_get_raw_color_profile_size(image);
        void *bytes = size ? malloc(size) : nullptr;
        if (bytes && is_ok(heif_image_handle_get_raw_color_profile(image, bytes))) blob = blob_from(bytes, size);
        free(bytes);
        return blob;
    }
    heif_item_id ids[32];
    int count = heif_image_handle_get_list_of_metadata_block_IDs(image, which == PART_EXIF ? "Exif" : "mime", ids, 32);
    for (int i = 0; i < count && !blob; i++) {
        if (which == PART_XMP && strcmp(heif_image_handle_get_metadata_content_type(image, ids[i]), "application/rdf+xml") != 0) continue;
        size_t size = heif_image_handle_get_metadata_size(image, ids[i]);
        void *bytes = size ? malloc(size) : nullptr;
        if (bytes && is_ok(heif_image_handle_get_metadata(image, ids[i], bytes))) blob = blob_from(bytes, size);
        free(bytes);
    }
    return blob;
}

typedef struct {
    redroom_blob_t *blob;
    size_t capacity;
} output_t;

static heif_error write_blob(heif_context *context, const void *data, size_t size, void *user) {
    output_t *output = user;
    if (blob_append(&output->blob, &output->capacity, data, size)) return (heif_error){heif_error_Ok, heif_suberror_Unspecified, "Success"};
    return (heif_error){heif_error_Memory_allocation_error, heif_suberror_Unspecified, "Out of memory"};
}

// Encodes RGB with 16 bits each, whose highest value is `(1 << bits) - 1`. Returns a blob, or 0 if
// this computer has no encoder for the format.
uint64_t redroom_heif_encode(const uint16_t *pixels, size_t length, uint32_t width, uint32_t height, uint32_t bits, uint32_t quality, uint32_t is_avif,
                             const uint8_t *icc, size_t icc_length, const uint8_t *exif, size_t exif_length, const uint8_t *xmp, size_t xmp_length) {
    if (length < (size_t)width * height * 3) return 0;
    output_t output = {0};
    heif_context *context = heif_context_alloc();
    heif_encoder *encoder = nullptr;
    heif_image *image = nullptr;
    heif_image_handle *handle = nullptr;
    heif_encoding_options *options = heif_encoding_options_alloc();
    bool is_deep = bits > 8;
    bool ok = context && options && is_ok(heif_context_get_encoder_for_format(context, is_avif ? heif_compression_AV1 : heif_compression_HEVC, &encoder))
        && is_ok(heif_image_create((int)width, (int)height, heif_colorspace_RGB, is_deep ? heif_chroma_interleaved_RRGGBB_LE : heif_chroma_interleaved_RGB, &image))
        && is_ok(heif_image_add_plane(image, heif_channel_interleaved, (int)width, (int)height, (int)bits));
    if (ok) {
        size_t stride = 0;
        uint8_t *plane = heif_image_get_plane2(image, heif_channel_interleaved, &stride);
        for (size_t y = 0; y < height; y++) {
            const uint16_t *line = pixels + y * width * 3;
            uint8_t *to = plane + y * stride;
            if (is_deep) memcpy(to, line, (size_t)width * 6);
            else for (size_t x = 0; x < (size_t)width * 3; x++) to[x] = (uint8_t)line[x];
        }
        if (icc_length) heif_image_set_raw_color_profile(image, "prof", icc, icc_length);
        heif_encoder_set_lossy_quality(encoder, (int)quality);
        heif_encoder_set_parameter_string(encoder, "chroma", quality >= 80 ? "444" : "420");
        if (is_avif) {
            heif_encoder_set_parameter_integer(encoder, "speed", 7);
            heif_encoder_set_parameter_integer(encoder, "threads", 16);
        } else {
            heif_encoder_set_parameter_string(encoder, "preset", "fast");
        }
        ok = is_ok(heif_context_encode_image(context, image, encoder, options, &handle));
    }
    if (ok && exif_length) ok = is_ok(heif_context_add_exif_metadata(context, handle, exif, (int)exif_length));
    if (ok && xmp_length) ok = is_ok(heif_context_add_XMP_metadata(context, handle, xmp, (int)xmp_length));
    if (ok) {
        heif_writer writer = {1, write_blob};
        ok = is_ok(heif_context_write(context, &writer, &output));
    }
    heif_image_handle_release(handle);
    heif_image_release(image);
    heif_encoder_release(encoder);
    heif_encoding_options_free(options);
    heif_context_free(context);
    if (!ok) {
        free(output.blob);
        return 0;
    }
    return (uint64_t)(uintptr_t)output.blob;
}

#else
typedef struct { uint32_t words[6]; } redroom_heif_info_t;
uint64_t redroom_heif_open(const uint8_t *data, size_t length) { return 0; }
void redroom_heif_close(uint64_t handle) {}
void redroom_heif_info(uint64_t handle, redroom_heif_info_t *out) {}
void redroom_heif_use_thumbnail(uint64_t handle, uint32_t longest) {}
int32_t redroom_heif_decode(uint64_t handle) { return 0; }
void redroom_heif_row(uint64_t handle, uint32_t row, uint16_t *out, size_t length) {}
uint64_t redroom_heif_part(uint64_t handle, uint32_t which) { return 0; }
uint64_t redroom_heif_encode(const uint16_t *pixels, size_t length, uint32_t width, uint32_t height, uint32_t bits, uint32_t quality, uint32_t is_avif,
                             const uint8_t *icc, size_t icc_length, const uint8_t *exif, size_t exif_length, const uint8_t *xmp, size_t xmp_length) { return 0; }
#endif
