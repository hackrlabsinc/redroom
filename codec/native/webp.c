// WebP, through libwebp.
#include "blob.h"

#if __has_include(<webp/encode.h>)
#include <webp/decode.h>
#include <webp/encode.h>
#if defined(__ELF__)
#pragma comment(lib, "webp")
#endif

int32_t redroom_webp_inspect(const uint8_t *data, size_t length, uint32_t *width, uint32_t *height) {
    WebPBitstreamFeatures features;
    if (WebPGetFeatures(data, length, &features) != VP8_STATUS_OK || features.has_animation) return 0;
    *width = (uint32_t)features.width;
    *height = (uint32_t)features.height;
    return 1;
}

int32_t redroom_webp_decode(const uint8_t *data, size_t length, uint8_t *out, size_t out_length, uint32_t width) {
    WebPDecoderConfig config;
    if (!WebPInitDecoderConfig(&config)) return 0;
    config.options.use_threads = 1;
    config.output.colorspace = MODE_RGBA;
    config.output.is_external_memory = 1;
    config.output.u.RGBA.rgba = out;
    config.output.u.RGBA.stride = (int)width * 4;
    config.output.u.RGBA.size = out_length;
    VP8StatusCode status = WebPDecode(data, length, &config);
    WebPFreeDecBuffer(&config.output);
    return status == VP8_STATUS_OK || status == VP8_STATUS_NOT_ENOUGH_DATA;
}

// Encodes RGBA. Returns a blob.
uint64_t redroom_webp_encode(const uint8_t *pixels, size_t length, uint32_t width, uint32_t height, uint32_t quality) {
    if (length < (size_t)width * height * 4 || width > WEBP_MAX_DIMENSION || height > WEBP_MAX_DIMENSION) return 0;
    WebPConfig config;
    WebPPicture picture;
    if (!WebPConfigPreset(&config, WEBP_PRESET_PHOTO, (float)quality) || !WebPPictureInit(&picture)) return 0;
    config.thread_level = 1;
    config.use_sharp_yuv = quality >= 80;
    picture.width = (int)width;
    picture.height = (int)height;
    WebPMemoryWriter writer;
    WebPMemoryWriterInit(&writer);
    picture.writer = WebPMemoryWrite;
    picture.custom_ptr = &writer;
    uint64_t blob = 0;
    if (WebPPictureImportRGBX(&picture, pixels, (int)width * 4) && WebPEncode(&config, &picture)) blob = blob_from(writer.mem, writer.size);
    WebPPictureFree(&picture);
    WebPMemoryWriterClear(&writer);
    return blob;
}

#else
int32_t redroom_webp_inspect(const uint8_t *data, size_t length, uint32_t *width, uint32_t *height) { return 0; }
int32_t redroom_webp_decode(const uint8_t *data, size_t length, uint8_t *out, size_t out_length, uint32_t width) { return 0; }
uint64_t redroom_webp_encode(const uint8_t *pixels, size_t length, uint32_t width, uint32_t height, uint32_t quality) { return 0; }
#endif
