#include <stddef.h>
#include <stdint.h>
#include <libraw/libraw.h>
#pragma comment(lib, "raw")
uint32_t redroom_raw_version(void) { return (uint32_t)libraw_versionNumber(); }
