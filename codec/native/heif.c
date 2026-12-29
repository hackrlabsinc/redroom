// HEIC, HEIF and AVIF, through libheif. It turns and flips pictures as the file says, so what
// comes out is upright.
#include "blob.h"

#if __has_include(<libheif/heif.h>)
#include <libheif/heif.h>
#if defined(__ELF__)
#pragma comment(lib, "heif")
#endif

typedef struct {
    heif_context *context;
    heif_image_handle *image;
} redroom_heif_t;

typedef struct {
    uint32_t width, height;
    uint32_t bits;
    uint32_t has_alpha;
    // As in ITU-T H.273, or 2 for unknown.
    uint32_t primaries, transfer;
} redroom_heif_info_t;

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

// Decodes to RGBA with 16 bits each, which reach `(1 << bits) - 1`.
int32_t redroom_heif_decode(uint64_t handle, uint16_t *out, size_t length, uint32_t width, uint32_t height) {
    redroom_heif_t *heif = (redroom_heif_t *)(uintptr_t)handle;
    int bits = heif_image_handle_get_luma_bits_per_pixel(heif->image);
    bool is_deep = bits > 8;
    heif_image *image = nullptr;
    heif_decoding_options *options = heif_decoding_options_alloc();
#if LIBHEIF_HAVE_VERSION(1, 23, 0)
    // Sony's files say the wrong range of brightness.
    if (options && options->version >= 9) options->autocorrect_broken_input = 1;
#endif
    heif_error error = heif_decode_image(heif->image, &image, heif_colorspace_RGB, is_deep ? heif_chroma_interleaved_RRGGBBAA_LE : heif_chroma_interleaved_RGBA, options);
    heif_decoding_options_free(options);
    if (!is_ok(error)) return 0;
    size_t stride = 0;
    const uint8_t *plane = heif_image_get_plane_readonly2(image, heif_channel_interleaved, &stride);
    bool fits = plane && length >= (size_t)width * height * 4 && heif_image_get_width(image, heif_channel_interleaved) == (int)width
        && heif_image_get_height(image, heif_channel_interleaved) == (int)height;
    if (fits) {
        for (size_t y = 0; y < height; y++) {
            const uint8_t *line = plane + y * stride;
            uint16_t *to = out + y * width * 4;
            if (is_deep) memcpy(to, line, (size_t)width * 8);
            else for (size_t x = 0; x < (size_t)width * 4; x++) to[x] = line[x];
        }
    }
    heif_image_release(image);
    return fits;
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
int32_t redroom_heif_decode(uint64_t handle, uint16_t *out, size_t length, uint32_t width, uint32_t height) { return 0; }
uint64_t redroom_heif_part(uint64_t handle, uint32_t which) { return 0; }
uint64_t redroom_heif_encode(const uint16_t *pixels, size_t length, uint32_t width, uint32_t height, uint32_t bits, uint32_t quality, uint32_t is_avif,
                             const uint8_t *icc, size_t icc_length, const uint8_t *exif, size_t exif_length, const uint8_t *xmp, size_t xmp_length) { return 0; }
#endif
