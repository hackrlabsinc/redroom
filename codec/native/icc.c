// ICC profiles with tables, through Little CMS. Blood converts the simple ones itself.
#include "blob.h"

#if __has_include(<lcms2.h>)
#include <lcms2.h>
#if defined(__ELF__)
#pragma comment(lib, "lcms2")
#endif

// From numbers with `channels` of 16 bits each to linear light with the primaries of Rec. 2020 and
// the white of D65, as floats. `is_inverted` is for the inks of some JPEGs, where 0 is full.
uint64_t redroom_icc_open(const uint8_t *profile, size_t length, uint32_t channels, uint32_t is_inverted) {
    cmsHPROFILE from = cmsOpenProfileFromMem(profile, (cmsUInt32Number)length);
    if (!from) return 0;
    cmsUInt32Number type = 0;
    cmsColorSpaceSignature space = cmsGetColorSpace(from);
    if (space == cmsSigRgbData && channels == 3) type = TYPE_RGB_16;
    if (space == cmsSigGrayData && channels == 1) type = TYPE_GRAY_16;
    if (space == cmsSigCmykData && channels == 4) type = is_inverted ? TYPE_CMYK_16_REV : TYPE_CMYK_16;
    cmsHTRANSFORM transform = nullptr;
    if (type) {
        cmsCIExyY white = {0.3127, 0.3290, 1.0};
        cmsCIExyYTRIPLE primaries = {{0.708, 0.292, 1.0}, {0.170, 0.797, 1.0}, {0.131, 0.046, 1.0}};
        cmsToneCurve *linear = cmsBuildGamma(nullptr, 1.0);
        cmsToneCurve *curves[3] = {linear, linear, linear};
        cmsHPROFILE to = cmsCreateRGBProfile(&white, &primaries, curves);
        if (to) {
            transform = cmsCreateTransform(from, type, to, TYPE_RGB_FLT, INTENT_RELATIVE_COLORIMETRIC,
                                           cmsFLAGS_NOCACHE | (space == cmsSigCmykData ? cmsFLAGS_BLACKPOINTCOMPENSATION : 0));
            cmsCloseProfile(to);
        }
        cmsFreeToneCurve(linear);
    }
    cmsCloseProfile(from);
    return (uint64_t)(uintptr_t)transform;
}

// Several threads may use one transform.
void redroom_icc_apply(uint64_t handle, const uint16_t *in, size_t in_length, float *out, size_t out_length) {
    cmsDoTransform((cmsHTRANSFORM)(uintptr_t)handle, in, out, (cmsUInt32Number)(out_length / 3));
}

void redroom_icc_close(uint64_t handle) { cmsDeleteTransform((cmsHTRANSFORM)(uintptr_t)handle); }

#else
uint64_t redroom_icc_open(const uint8_t *profile, size_t length, uint32_t channels, uint32_t is_inverted) { return 0; }
void redroom_icc_apply(uint64_t handle, const uint16_t *in, size_t in_length, float *out, size_t out_length) {}
void redroom_icc_close(uint64_t handle) {}
#endif
