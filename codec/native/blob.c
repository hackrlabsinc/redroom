#include "blob.h"

uint64_t redroom_blob_length(uint64_t handle) { return handle ? ((redroom_blob_t *)(uintptr_t)handle)->length : 0; }

// Copies the bytes to `out` and frees them.
void redroom_blob_take(uint64_t handle, uint8_t *out, size_t length) {
    redroom_blob_t *blob = (redroom_blob_t *)(uintptr_t)handle;
    if (!blob) return;
    memcpy(out, blob->bytes, length < blob->length ? length : blob->length);
    free(blob);
}
