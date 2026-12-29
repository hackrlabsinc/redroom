// JPEG XL, through libjxl.
#include "blob.h"

#if __has_include(<jxl/decode.h>)
#include <jxl/cms.h>
#include <jxl/decode.h>
#include <jxl/encode.h>
#include <jxl/thread_parallel_runner.h>
#if defined(__ELF__)
#pragma comment(lib, "jxl")
#pragma comment(lib, "jxl_cms")
#pragma comment(lib, "jxl_threads")
#endif

typedef struct {
    uint32_t width, height;
    uint16_t *pixels;
    uint64_t parts[3];
} redroom_jxl_t;

enum { PART_ICC, PART_EXIF, PART_XMP };

static void free_jxl(redroom_jxl_t *jxl) {
    for (int i = 0; i < 3; i++) free((void *)(uintptr_t)jxl->parts[i]);
    free(jxl->pixels);
    free(jxl);
}

// Reads one metadata box to its end. Returns a blob.
static uint64_t read_box(JxlDecoder *decoder, JxlDecoderStatus *status) {
    redroom_blob_t *blob = nullptr;
    size_t capacity = 0;
    uint8_t chunk[16384];
    do {
        if (JxlDecoderSetBoxBuffer(decoder, chunk, sizeof chunk) != JXL_DEC_SUCCESS) break;
        *status = JxlDecoderProcessInput(decoder);
        size_t rest = JxlDecoderReleaseBoxBuffer(decoder);
        if (!blob_append(&blob, &capacity, chunk, sizeof chunk - rest)) break;
    } while (*status == JXL_DEC_BOX_NEED_MORE_OUTPUT);
    return (uint64_t)(uintptr_t)blob;
}

// Decodes the first frame upright, to RGBA with 16 bits each, or only reads what is around it.
uint64_t redroom_jxl_open(const uint8_t *data, size_t length, uint32_t with_pixels) {
    JxlSignature signature = JxlSignatureCheck(data, length);
    if (signature != JXL_SIG_CODESTREAM && signature != JXL_SIG_CONTAINER) return 0;
    redroom_jxl_t *jxl = calloc(1, sizeof *jxl);
    JxlDecoder *decoder = JxlDecoderCreate(nullptr);
    void *runner = JxlThreadParallelRunnerCreate(nullptr, JxlThreadParallelRunnerDefaultNumWorkerThreads());
    bool has_picture = false;
    if (jxl && decoder && runner) {
        JxlDecoderSubscribeEvents(decoder, JXL_DEC_BASIC_INFO | JXL_DEC_COLOR_ENCODING | JXL_DEC_BOX | JXL_DEC_BOX_COMPLETE | (with_pixels ? JXL_DEC_FULL_IMAGE : 0));
        JxlDecoderSetParallelRunner(decoder, JxlThreadParallelRunner, runner);
        JxlDecoderSetCms(decoder, *JxlGetDefaultCms());
        JxlDecoderSetDecompressBoxes(decoder, JXL_TRUE);
        JxlDecoderSetInput(decoder, data, length);
        JxlDecoderCloseInput(decoder);
        const JxlPixelFormat format = {4, JXL_TYPE_UINT16, JXL_NATIVE_ENDIAN, 0};
        JxlDecoderStatus status = JxlDecoderProcessInput(decoder);
        while (status != JXL_DEC_ERROR && status != JXL_DEC_SUCCESS && status != JXL_DEC_NEED_MORE_INPUT) {
            JxlDecoderStatus next = JXL_DEC_ERROR;
            bool has_next = false;
            if (status == JXL_DEC_BASIC_INFO) {
                JxlBasicInfo info;
                if (JxlDecoderGetBasicInfo(decoder, &info) != JXL_DEC_SUCCESS || (uint64_t)info.xsize * info.ysize > 400000000u) break;
                jxl->width = info.xsize;
                jxl->height = info.ysize;
                has_picture = !with_pixels;
            } else if (status == JXL_DEC_COLOR_ENCODING) {
                size_t size = 0;
                if (JxlDecoderGetICCProfileSize(decoder, JXL_COLOR_PROFILE_TARGET_DATA, &size) == JXL_DEC_SUCCESS) {
                    uint8_t *icc = malloc(size);
                    if (icc && JxlDecoderGetColorAsICCProfile(decoder, JXL_COLOR_PROFILE_TARGET_DATA, icc, size) == JXL_DEC_SUCCESS) jxl->parts[PART_ICC] = blob_from(icc, size);
                    free(icc);
                }
            } else if (status == JXL_DEC_BOX) {
                JxlBoxType type;
                if (JxlDecoderGetBoxType(decoder, type, JXL_TRUE) != JXL_DEC_SUCCESS) break;
                int part = memcmp(type, "Exif", 4) == 0 ? PART_EXIF : memcmp(type, "xml ", 4) == 0 ? PART_XMP : -1;
                if (part >= 0 && !jxl->parts[part]) {
                    jxl->parts[part] = read_box(decoder, &next);
                    has_next = true;
                }
            } else if (status == JXL_DEC_NEED_IMAGE_OUT_BUFFER) {
                size_t size = 0;
                if (JxlDecoderImageOutBufferSize(decoder, &format, &size) != JXL_DEC_SUCCESS) break;
                jxl->pixels = malloc(size);
                if (!jxl->pixels || JxlDecoderSetImageOutBuffer(decoder, &format, jxl->pixels, size) != JXL_DEC_SUCCESS) break;
            } else if (status == JXL_DEC_FULL_IMAGE) {
                has_picture = true;
                // Metadata may come after the picture, but not after more frames of an animation.
                JxlDecoderSubscribeEvents(decoder, JXL_DEC_BOX);
            }
            status = has_next ? next : JxlDecoderProcessInput(decoder);
        }
    }
    JxlThreadParallelRunnerDestroy(runner);
    JxlDecoderDestroy(decoder);
    if (has_picture) return (uint64_t)(uintptr_t)jxl;
    if (jxl) free_jxl(jxl);
    return 0;
}

void redroom_jxl_size(uint64_t handle, uint32_t *width, uint32_t *height) {
    const redroom_jxl_t *jxl = (redroom_jxl_t *)(uintptr_t)handle;
    *width = jxl->width;
    *height = jxl->height;
}

void redroom_jxl_copy(uint64_t handle, uint16_t *out, size_t length) {
    const redroom_jxl_t *jxl = (redroom_jxl_t *)(uintptr_t)handle;
    size_t size = (size_t)jxl->width * jxl->height * 4;
    if (jxl->pixels) memcpy(out, jxl->pixels, (length < size ? length : size) * sizeof *out);
}

// Hands over a blob, or 0 if the file doesn't have that part.
uint64_t redroom_jxl_part(uint64_t handle, uint32_t which) {
    redroom_jxl_t *jxl = (redroom_jxl_t *)(uintptr_t)handle;
    uint64_t part = which < 3 ? jxl->parts[which] : 0;
    if (which < 3) jxl->parts[which] = 0;
    return part;
}

void redroom_jxl_close(uint64_t handle) { free_jxl((redroom_jxl_t *)(uintptr_t)handle); }

// Encodes RGB with 16 bits each. `bits` is how many of them matter. Returns a blob.
uint64_t redroom_jxl_encode(const uint16_t *pixels, size_t length, uint32_t width, uint32_t height, uint32_t bits, uint32_t quality,
                            const uint8_t *icc, size_t icc_length, const uint8_t *exif, size_t exif_length, const uint8_t *xmp, size_t xmp_length) {
    if (length < (size_t)width * height * 3) return 0;
    JxlEncoder *encoder = JxlEncoderCreate(nullptr);
    void *runner = JxlThreadParallelRunnerCreate(nullptr, JxlThreadParallelRunnerDefaultNumWorkerThreads());
    redroom_blob_t *blob = nullptr;
    size_t capacity = 0;
    bool ok = encoder && runner && JxlEncoderSetParallelRunner(encoder, JxlThreadParallelRunner, runner) == JXL_ENC_SUCCESS;
    if (ok) {
        JxlEncoderSetCms(encoder, *JxlGetDefaultCms());
        JxlBasicInfo info;
        JxlEncoderInitBasicInfo(&info);
        info.xsize = width;
        info.ysize = height;
        info.bits_per_sample = bits;
        info.num_color_channels = 3;
        info.uses_original_profile = quality >= 100;
        ok = JxlEncoderUseContainer(encoder, JXL_TRUE) == JXL_ENC_SUCCESS && JxlEncoderUseBoxes(encoder) == JXL_ENC_SUCCESS
            && JxlEncoderSetCodestreamLevel(encoder, 10) == JXL_ENC_SUCCESS && JxlEncoderSetBasicInfo(encoder, &info) == JXL_ENC_SUCCESS
            && JxlEncoderSetICCProfile(encoder, icc, icc_length) == JXL_ENC_SUCCESS;
    }
    if (ok) {
        JxlEncoderFrameSettings *settings = JxlEncoderFrameSettingsCreate(encoder, nullptr);
        JxlEncoderFrameSettingsSetOption(settings, JXL_ENC_FRAME_SETTING_EFFORT, 5);
        if (quality >= 100) JxlEncoderSetFrameLossless(settings, JXL_TRUE);
        else JxlEncoderSetFrameDistance(settings, JxlEncoderDistanceFromQuality((float)quality));
        const JxlPixelFormat format = {3, JXL_TYPE_UINT16, JXL_NATIVE_ENDIAN, 0};
        ok = JxlEncoderAddImageFrame(settings, &format, pixels, (size_t)width * height * 3 * sizeof *pixels) == JXL_ENC_SUCCESS;
    }
    if (ok && exif_length) ok = JxlEncoderAddBox(encoder, "Exif", exif, exif_length, JXL_FALSE) == JXL_ENC_SUCCESS;
    if (ok && xmp_length) ok = JxlEncoderAddBox(encoder, "xml ", xmp, xmp_length, JXL_FALSE) == JXL_ENC_SUCCESS;
    if (ok) {
        JxlEncoderCloseInput(encoder);
        uint8_t chunk[65536];
        JxlEncoderStatus status;
        do {
            uint8_t *next = chunk;
            size_t rest = sizeof chunk;
            status = JxlEncoderProcessOutput(encoder, &next, &rest);
            ok = status != JXL_ENC_ERROR && blob_append(&blob, &capacity, chunk, sizeof chunk - rest);
        } while (ok && status == JXL_ENC_NEED_MORE_OUTPUT);
    }
    JxlEncoderDestroy(encoder);
    JxlThreadParallelRunnerDestroy(runner);
    if (!ok) {
        free(blob);
        return 0;
    }
    return (uint64_t)(uintptr_t)blob;
}

#else
uint64_t redroom_jxl_open(const uint8_t *data, size_t length, uint32_t with_pixels) { return 0; }
void redroom_jxl_size(uint64_t handle, uint32_t *width, uint32_t *height) {}
void redroom_jxl_copy(uint64_t handle, uint16_t *out, size_t length) {}
uint64_t redroom_jxl_part(uint64_t handle, uint32_t which) { return 0; }
void redroom_jxl_close(uint64_t handle) {}
uint64_t redroom_jxl_encode(const uint16_t *pixels, size_t length, uint32_t width, uint32_t height, uint32_t bits, uint32_t quality,
                            const uint8_t *icc, size_t icc_length, const uint8_t *exif, size_t exif_length, const uint8_t *xmp, size_t xmp_length) { return 0; }
#endif
