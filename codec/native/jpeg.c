// JPEG, through libjpeg-turbo.
#include "blob.h"

#if __has_include(<turbojpeg.h>)
#include <turbojpeg.h>
#if defined(__ELF__)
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

// Encodes RGBA, without alpha. Returns a blob.
uint64_t redroom_jpeg_encode(const uint8_t *pixels, size_t length, uint32_t width, uint32_t height, uint32_t quality) {
    if (length < (size_t)width * height * 4 || width > 65500 || height > 65500) return 0;
    tjhandle jpeg = tj3Init(TJINIT_COMPRESS);
    if (!jpeg) return 0;
    tj3Set(jpeg, TJPARAM_QUALITY, (int)quality);
    // Colors at full resolution, except where the person asked for a small file.
    tj3Set(jpeg, TJPARAM_SUBSAMP, quality >= 80 ? TJSAMP_444 : quality >= 60 ? TJSAMP_422 : TJSAMP_420);
    tj3Set(jpeg, TJPARAM_OPTIMIZE, 1);
    unsigned char *encoded = nullptr;
    size_t size = 0;
    uint64_t blob = 0;
    if (tj3Compress8(jpeg, pixels, (int)width, 0, (int)height, TJPF_RGBA, &encoded, &size) == 0) blob = blob_from(encoded, size);
    tj3Free(encoded);
    tj3Destroy(jpeg);
    return blob;
}

#else
int32_t redroom_jpeg_inspect(const uint8_t *data, size_t length, uint32_t *width, uint32_t *height, uint32_t *is_cmyk) { return 0; }
int32_t redroom_jpeg_decode(const uint8_t *data, size_t length, uint32_t eighths, uint8_t *out, size_t out_length) { return 0; }
uint64_t redroom_jpeg_encode(const uint8_t *pixels, size_t length, uint32_t width, uint32_t height, uint32_t quality) { return 0; }
#endif
