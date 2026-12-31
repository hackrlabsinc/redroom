// Raw files, through LibRaw. Blood does the pixel work, so this only unpacks, names colors and
// hands out rows. A handle is a `libraw_data_t *`. Rows may be read from several threads at once.
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "xtrans.h"

#if __has_include(<libraw/libraw.h>)
#include <libraw/libraw.h>
#if defined(__ELF__)
#pragma comment(lib, "raw_r")
#endif

enum { KIND_MOSAIC = 1, KIND_LINEAR = 2, KIND_PROCESSED = 3 };
enum { PATTERN = 6 };

typedef struct {
    uint32_t width, height;
    uint32_t kind;
    uint32_t is_xtrans;
    uint32_t flip;
    uint32_t focal_length_35;
    uint32_t iso;
    uint32_t dng_matrix_count;
    float exposure_time, aperture, focal_length;
    // Stops that the maker meant a converter to add.
    float exposure;
    float multipliers[4];
    float matrix[12];
    float dng_matrices[24];
    float dng_temperatures[2];
    float camera_to_srgb[12];
    // The color of each site from the top left of the crop, in rows of 6: 0 red, 1 green, 2 blue.
    uint32_t pattern[PATTERN * PATTERN];
} redroom_raw_info_t;

typedef struct { uint32_t left, top, width, height; } crop_t;

static crop_t visible_crop(const libraw_data_t *raw) {
    const libraw_image_sizes_t *sizes = &raw->sizes;
    crop_t whole = {0, 0, sizes->width, sizes->height};
    const libraw_raw_inset_crop_t *inset = &sizes->raw_inset_crops[0];
    uint32_t width = inset->cwidth, height = inset->cheight;
    // A crop much smaller than the sensor is a crop mode that the person can undo.
    if (width > whole.width || height > whole.height || width * 10 < whole.width * 9 || height * 10 < whole.height * 9) return whole;
    uint32_t left = (whole.width - width) / 2, top = (whole.height - height) / 2;
    if (inset->cleft != 0xffff && inset->ctop != 0xffff) {
        if (inset->cleft < sizes->left_margin || inset->ctop < sizes->top_margin) return whole;
        left = inset->cleft - sizes->left_margin;
        top = inset->ctop - sizes->top_margin;
        if (left + width > whole.width || top + height > whole.height) return whole;
    }
    return (crop_t){left, top, width, height};
}

static int is_bayer(const libraw_data_t *raw) {
    unsigned filters = raw->idata.filters;
    return filters > 1000 && filters == (filters & 0xff) * 0x01010101u;
}

static uint32_t kind_of(libraw_data_t *raw) {
    const libraw_rawdata_t *data = &raw->rawdata;
    int is_plain = raw->idata.colors == 3 && !raw->idata.is_foveon && data->ioparams.fuji_width == 0
        && raw->sizes.pixel_aspect > 0.995 && raw->sizes.pixel_aspect < 1.005
        && !data->ph1_cblack && !data->ph1_rblack && raw->color.phase_one_data.format == 0;
    if (is_plain && (data->raw_image || data->float_image) && (is_bayer(raw) || raw->idata.filters == LIBRAW_XTRANS)) return KIND_MOSAIC;
    if (is_plain && raw->idata.filters == 0 && (data->color3_image || data->color4_image || data->float3_image || data->float4_image)) return KIND_LINEAR;
    return KIND_PROCESSED;
}

// In kelvin, from the names of light sources that Exif numbers.
static float illuminant_temperature(unsigned illuminant) {
    switch (illuminant) {
    case 1: case 4: case 9: case 18: case 20: return 5500;
    case 2: case 14: return 4150;
    case 3: case 17: return 2856;
    case 10: case 19: case 21: return 6504;
    case 11: case 22: return 7504;
    case 12: return 6430;
    case 13: case 23: return 5000;
    case 15: return 3450;
    case 24: return 3200;
    default: return 0;
    }
}

uint64_t redroom_raw_open(const uint8_t *path, size_t length) {
    char *name = malloc(length + 1);
    if (!name) return 0;
    memcpy(name, path, length);
    name[length] = 0;
    libraw_data_t *raw = libraw_init(LIBRAW_OPTIONS_NONE);
    if (raw) {
        raw->rawparams.options &= ~LIBRAW_RAWOPTIONS_CONVERTFLOAT_TO_INT;
        raw->rawparams.max_raw_memory_mb = 4096;
        if (libraw_open_file(raw, name) != LIBRAW_SUCCESS) {
            libraw_close(raw);
            raw = nullptr;
        }
    }
    free(name);
    return (uint64_t)(uintptr_t)raw;
}

void redroom_raw_close(uint64_t handle) { libraw_close((libraw_data_t *)(uintptr_t)handle); }

int32_t redroom_raw_unpack(uint64_t handle) { return libraw_unpack((libraw_data_t *)(uintptr_t)handle); }

void redroom_raw_info(uint64_t handle, redroom_raw_info_t *out) {
    libraw_data_t *raw = (libraw_data_t *)(uintptr_t)handle;
    memset(out, 0, sizeof *out);
    crop_t crop = visible_crop(raw);
    out->width = crop.width;
    out->height = crop.height;
    out->kind = kind_of(raw);
    out->is_xtrans = raw->idata.filters == LIBRAW_XTRANS;
    out->flip = (uint32_t)raw->sizes.flip;
    out->focal_length_35 = raw->lens.FocalLengthIn35mmFormat;
    out->iso = raw->other.iso_speed > 0 && raw->other.iso_speed < 1e8f ? (uint32_t)(raw->other.iso_speed + 0.5f) : 0;
    out->exposure_time = raw->other.shutter;
    out->aperture = raw->other.aperture;
    out->focal_length = raw->other.focal_len;

    float baseline = raw->color.dng_levels.baseline_exposure;
    float shift = raw->makernotes.common.ExposureCalibrationShift;
    if (raw->idata.dng_version && baseline > -10 && baseline < 10) out->exposure = baseline;
    else if (shift > -8 && shift < 0) out->exposure = -shift;

    // Without the camera's white, use the one that LibRaw has for daylight.
    const float *multipliers = raw->color.cam_mul[0] > 0 && raw->color.cam_mul[2] > 0 ? raw->color.cam_mul : raw->color.pre_mul;
    for (int c = 0; c < 4; c++) out->multipliers[c] = multipliers[c];
    for (int c = 0; c < 4; c++) for (int i = 0; i < 3; i++) out->matrix[c * 3 + i] = raw->color.cam_xyz[c][i];
    for (int i = 0; i < 3; i++) for (int c = 0; c < 4; c++) out->camera_to_srgb[i * 4 + c] = raw->color.rgb_cam[i][c];
    if (raw->idata.dng_version) {
        for (int k = 0; k < 2; k++) {
            const libraw_dng_color_t *color = &raw->color.dng_color[k];
            if (color->colormatrix[1][1] == 0) break;
            out->dng_matrix_count = (uint32_t)k + 1;
            out->dng_temperatures[k] = illuminant_temperature(color->illuminant);
            for (int c = 0; c < 4; c++) {
                float balance = raw->color.dng_levels.analogbalance[c] > 0 ? raw->color.dng_levels.analogbalance[c] : 1;
                for (int i = 0; i < 3; i++) {
                    float sum = 0;
                    for (int j = 0; j < 4; j++) sum += color->calibration[c][j] * color->colormatrix[j][i];
                    if (color->calibration[0][0] == 0) sum = color->colormatrix[c][i];
                    out->dng_matrices[k * 12 + c * 3 + i] = sum * balance;
                }
            }
        }
    }
    for (uint32_t y = 0; y < PATTERN; y++) for (uint32_t x = 0; x < PATTERN; x++) {
        int color = raw->idata.filters ? libraw_COLOR(raw, (int)(crop.top + y), (int)(crop.left + x)) : 1;
        out->pattern[y * PATTERN + x] = color == 3 ? 1 : (uint32_t)color;
    }
}

enum { TEXT_MAKE, TEXT_MODEL, TEXT_LENS, TEXT_SERIAL, TEXT_SOFTWARE, TEXT_ARTIST, TEXT_XMP };

// Copies as much as fits, and returns the length of all of it.
uint64_t redroom_raw_text(uint64_t handle, uint32_t which, uint8_t *out, size_t capacity) {
    const libraw_data_t *raw = (libraw_data_t *)(uintptr_t)handle;
    const char *text = "";
    size_t length = SIZE_MAX;
    switch (which) {
    case TEXT_MAKE: text = raw->idata.normalized_make; break;
    case TEXT_MODEL: text = raw->idata.normalized_model; break;
    case TEXT_LENS: text = raw->lens.makernotes.Lens[0] ? raw->lens.makernotes.Lens : raw->lens.Lens; break;
    case TEXT_SERIAL: text = raw->shootinginfo.BodySerial; break;
    case TEXT_SOFTWARE: text = raw->idata.software; break;
    case TEXT_ARTIST: text = raw->other.artist; break;
    case TEXT_XMP:
        if (raw->idata.xmpdata) {
            text = raw->idata.xmpdata;
            length = raw->idata.xmplen;
        }
        break;
    }
    if (length == SIZE_MAX) length = strlen(text);
    memcpy(out, text, length < capacity ? length : capacity);
    return length;
}

static float white_level(const libraw_data_t *raw, int color) {
    float white = (float)raw->color.maximum;
    float linear = (float)raw->color.linear_max[color];
    return linear > 0 && linear < white ? linear : white;
}

// One row of the crop. A mosaic has one number per pixel and the others have three. 1.0 is the white
// level of the sensor, without white balance.
void redroom_raw_row(uint64_t handle, uint32_t row, float *out, size_t count) {
    libraw_data_t *raw = (libraw_data_t *)(uintptr_t)handle;
    const libraw_rawdata_t *data = &raw->rawdata;
    const libraw_colordata_t *color = &raw->color;
    crop_t crop = visible_crop(raw);
    uint32_t y = crop.top + row;
    size_t raw_row = (size_t)y + raw->sizes.top_margin;
    size_t raw_left = (size_t)crop.left + raw->sizes.left_margin;
    unsigned rows = color->cblack[4], columns = color->cblack[5];
    int has_tile = rows && columns;
    uint32_t kind = kind_of(raw);

    if (kind == KIND_MOSAIC) {
        // Colors repeat every 6 sites, so do most black levels.
        float scale[PATTERN], black[PATTERN];
        for (uint32_t i = 0; i < PATTERN; i++) {
            int c = libraw_COLOR(raw, (int)y, (int)(crop.left + i));
            black[i] = (float)color->black + (float)color->cblack[c];
            float white = data->float_image ? (color->fmaximum > 0 ? color->fmaximum : 1) : white_level(raw, c);
            if (data->float_image) black[i] = 0;
            float tile = has_tile && !data->float_image ? (float)color->cblack[6 + (y % rows) * columns] : 0;
            scale[i] = 1 / (white - black[i] - tile > 1e-3f ? white - black[i] - tile : 1);
        }
        const unsigned *tile = has_tile && !data->float_image ? &color->cblack[6 + (y % rows) * columns] : nullptr;
        size_t pitch = raw->sizes.raw_pitch / (data->float_image ? sizeof(float) : sizeof(uint16_t));
        size_t start = raw_row * pitch + raw_left;
        uint32_t i = 0;
        for (size_t x = 0; x < count; x++) {
            float value = data->float_image ? data->float_image[start + x] : (float)data->raw_image[start + x];
            if (tile) value -= (float)tile[(crop.left + x) % columns];
            out[x] = (value - black[i]) * scale[i];
            if (++i == PATTERN) i = 0;
        }
        return;
    }

    if (kind == KIND_LINEAR) {
        size_t width = count / 3;
        float black[3], scale[3];
        int is_float = data->float3_image || data->float4_image;
        for (int c = 0; c < 3; c++) {
            black[c] = is_float ? 0 : (float)color->black + (float)color->cblack[c];
            if (!is_float && has_tile) black[c] += (float)color->cblack[6];
            float white = is_float ? 1 : white_level(raw, c);
            scale[c] = 1 / (white - black[c] > 1e-3f ? white - black[c] : 1);
        }
        const uint8_t *base = data->float3_image ? (const uint8_t *)data->float3_image
            : data->float4_image ? (const uint8_t *)data->float4_image
            : data->color3_image ? (const uint8_t *)data->color3_image : (const uint8_t *)data->color4_image;
        size_t channels = data->float3_image || data->color3_image ? 3 : 4;
        base += raw_row * raw->sizes.raw_pitch;
        for (size_t x = 0; x < width; x++) for (size_t c = 0; c < 3; c++) {
            size_t at = (raw_left + x) * channels + c;
            float value = is_float ? ((const float *)base)[at] : (float)((const uint16_t *)base)[at];
            out[x * 3 + c] = (value - black[c]) * scale[c];
        }
        return;
    }

}

// One row of what `redroom_raw_process` made, with three numbers per pixel.
void redroom_raw_processed_row(uint64_t handle, uint32_t row, float *out, size_t count) {
    const libraw_data_t *raw = (libraw_data_t *)(uintptr_t)handle;
    crop_t crop = visible_crop(raw);
    const uint16_t (*pixels)[4] = (const uint16_t (*)[4])raw->image + (size_t)row * raw->sizes.iwidth;
    if (raw->sizes.iwidth == raw->sizes.width && raw->sizes.iheight == raw->sizes.height) pixels += (size_t)crop.top * raw->sizes.iwidth + crop.left;
    for (size_t x = 0; x < count / 3; x++) for (size_t c = 0; c < 3; c++) out[x * 3 + c] = (float)pixels[x][c] * (1.0f / 65535.0f);
}

// Starts to demosaic an X-Trans sensor. Colors come out balanced and scaled so that the largest of
// `multipliers` reaches 1.0. Returns 0 for sensors that need LibRaw.
uint64_t redroom_xtrans_open(uint64_t handle, const float *multipliers, size_t count) {
    static const double xyz[3][3] = {{0.4124564, 0.3575761, 0.1804375}, {0.2126729, 0.7151522, 0.0721750}, {0.0193339, 0.1191920, 0.9503041}};
    static const float white[3] = {0.95047f, 1.0f, 1.08883f};
    libraw_data_t *raw = (libraw_data_t *)(uintptr_t)handle;
    const libraw_image_sizes_t *sizes = &raw->sizes;
    const libraw_colordata_t *color = &raw->color;
    if (count < 3 || raw->idata.filters != LIBRAW_XTRANS || kind_of(raw) != KIND_MOSAIC || !raw->rawdata.raw_image) return 0;
    if (sizes->left_margin + sizes->width > sizes->raw_width || sizes->top_margin + sizes->height > sizes->raw_height) return 0;
    // Black that differs within the pattern.
    unsigned tile = color->cblack[4] * color->cblack[5], shared = tile ? color->cblack[6] : 0;
    for (unsigned i = 0; i < tile; i++) if (color->cblack[6 + i] != shared) return 0;

    size_t pitch = sizes->raw_pitch / sizeof(uint16_t);
    crop_t crop = visible_crop(raw);
    xtrans_photo_t photo = {
        .sites = raw->rawdata.raw_image + sizes->top_margin * pitch + sizes->left_margin,
        .pitch = pitch,
        .width = sizes->width,
        .height = sizes->height,
        .crop_top = (int)crop.top,
        .crop_left = (int)crop.left,
    };
    for (int i = 0; i < PATTERN * PATTERN; i++) photo.pattern[i] = (uint8_t)raw->idata.xtrans[i / PATTERN][i % PATTERN];
    unsigned least = color->cblack[3];
    float largest = 0;
    for (int c = 0; c < 3; c++) {
        least = color->cblack[c] < least ? color->cblack[c] : least;
        largest = multipliers[c] > largest ? multipliers[c] : largest;
        photo.black[c] = (int)(color->black + color->cblack[c] + shared);
    }
    unsigned range = color->maximum - (color->black + least + shared);
    if (color->linear_max[0] && color->linear_max[0] < color->maximum) range = color->linear_max[0] - color->black;
    if ((int)range <= 0 || largest <= 0.00001f) return 0;
    for (int c = 0; c < 3; c++) {
        photo.scale[c] = multipliers[c] / largest * 65535.f / (float)range;
        for (int i = 0; i < 3; i++) for (int k = 0; k < 3; k++) photo.camera_to_xyz[i][c] += (float)(xyz[i][k] * color->rgb_cam[k][c] / white[i]);
    }
    return xtrans_open(&photo);
}

// Demosaics with LibRaw, for sensors that Blood has no code for. Pixels stay in the colors of the
// camera if it has three, balanced and scaled so that the largest of `multipliers` reaches 1.0, or
// become linear sRGB. Writes the size, which LibRaw may change. Returns 1 for camera colors, 2 for
// sRGB, or a negative error.
int32_t redroom_raw_process(uint64_t handle, const float *multipliers, size_t count, uint32_t half, uint32_t *width, uint32_t *height) {
    libraw_data_t *raw = (libraw_data_t *)(uintptr_t)handle;
    libraw_output_params_t *params = &raw->params;
    int is_camera = raw->idata.colors == 3 && !raw->idata.is_foveon;
    for (size_t c = 0; c < 4 && c < count; c++) params->user_mul[c] = multipliers[c];
    params->output_color = is_camera ? 0 : 1;
    params->output_bps = 16;
    params->gamm[0] = params->gamm[1] = 1;
    params->no_auto_bright = 1;
    params->adjust_maximum_thr = 0;
    params->highlight = 1;
    params->half_size = half != 0;
    // One pass is close to three for X-Trans, in half the time.
    params->user_qual = raw->idata.filters == LIBRAW_XTRANS ? 2 : 3;
    if (raw->color.linear_max[0] && raw->color.linear_max[0] < raw->color.maximum) params->user_sat = (int)(raw->color.linear_max[0] - raw->color.black);
    int error = libraw_dcraw_process(raw);
    if (error != LIBRAW_SUCCESS) return error < 0 ? error : -1;
    crop_t crop = visible_crop(raw);
    int is_whole = raw->sizes.iwidth == raw->sizes.width && raw->sizes.iheight == raw->sizes.height;
    *width = is_whole ? crop.width : raw->sizes.iwidth;
    *height = is_whole ? crop.height : raw->sizes.iheight;
    return is_camera ? 1 : 2;
}

// Finds the smallest JPEG preview whose longest side is at least `longest`, or else the largest one.
// Others only count if there is no JPEG, since cameras leave their colors unprocessed. Returns
// its length in bytes, or 0. Previews without a format of their own have a `width` and are RGB.
uint64_t redroom_raw_preview(uint64_t handle, uint32_t longest, uint32_t *width, uint32_t *height) {
    libraw_data_t *raw = (libraw_data_t *)(uintptr_t)handle;
    const libraw_thumbnail_list_t *list = &raw->thumbs_list;
    int count = list->thumbcount < LIBRAW_THUMBNAIL_MAXCOUNT ? list->thumbcount : LIBRAW_THUMBNAIL_MAXCOUNT;
    uint32_t sizes[LIBRAW_THUMBNAIL_MAXCOUNT];
    bool has_jpeg = false;
    for (int i = 0; i < count; i++) has_jpeg |= list->thumblist[i].tformat == LIBRAW_INTERNAL_THUMBNAIL_JPEG;
    for (int i = 0; i < count; i++) {
        uint32_t w = list->thumblist[i].twidth, h = list->thumblist[i].theight;
        sizes[i] = w > h ? w : h;
        // Files that don't say the size of a preview have it at full size.
        if (sizes[i] == 0) sizes[i] = 100000;
        if (has_jpeg && list->thumblist[i].tformat != LIBRAW_INTERNAL_THUMBNAIL_JPEG) sizes[i] = 0;
    }
    for (int attempt = 0; attempt < count; attempt++) {
        int best = -1;
        for (int i = 0; i < count; i++) {
            if (sizes[i] == 0) continue;
            if (best < 0) best = i;
            else if (sizes[best] < longest ? sizes[i] > sizes[best] : sizes[i] >= longest && sizes[i] < sizes[best]) best = i;
        }
        if (best < 0) break;
        sizes[best] = 0;
        if (libraw_unpack_thumb_ex(raw, best) != LIBRAW_SUCCESS || !raw->thumbnail.thumb) continue;
        *width = *height = 0;
        if (raw->thumbnail.tformat == LIBRAW_THUMBNAIL_JPEG) return raw->thumbnail.tlength;
        if (raw->thumbnail.tformat == LIBRAW_THUMBNAIL_BITMAP && raw->thumbnail.tcolors == 3) {
            *width = raw->thumbnail.twidth;
            *height = raw->thumbnail.theight;
            if (raw->thumbnail.tlength >= (size_t)*width * *height * 3) return raw->thumbnail.tlength;
        }
    }
    return 0;
}

void redroom_raw_preview_copy(uint64_t handle, uint8_t *out, size_t length) {
    const libraw_data_t *raw = (libraw_data_t *)(uintptr_t)handle;
    memcpy(out, raw->thumbnail.thumb, length < raw->thumbnail.tlength ? length : raw->thumbnail.tlength);
}

#else
typedef struct { uint32_t words[128]; } redroom_raw_info_t;
uint64_t redroom_raw_open(const uint8_t *path, size_t length) { return 0; }
void redroom_raw_close(uint64_t handle) {}
int32_t redroom_raw_unpack(uint64_t handle) { return -1; }
void redroom_raw_info(uint64_t handle, redroom_raw_info_t *out) {}
uint64_t redroom_raw_text(uint64_t handle, uint32_t which, uint8_t *out, size_t capacity) { return 0; }
void redroom_raw_row(uint64_t handle, uint32_t row, float *out, size_t count) {}
void redroom_raw_processed_row(uint64_t handle, uint32_t row, float *out, size_t count) {}
uint64_t redroom_xtrans_open(uint64_t handle, const float *multipliers, size_t count) { return 0; }
int32_t redroom_raw_process(uint64_t handle, const float *multipliers, size_t count, uint32_t half, uint32_t *width, uint32_t *height) { return -1; }
uint64_t redroom_raw_preview(uint64_t handle, uint32_t longest, uint32_t *width, uint32_t *height) { return 0; }
void redroom_raw_preview_copy(uint64_t handle, uint8_t *out, size_t length) {}
#endif
