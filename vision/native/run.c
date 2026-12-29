// Runs ONNX models on the CPU, through ONNX Runtime. Models are files in the folder that the
// environment variable REDROOM_MODELS names. Each opens once and stays open.
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if __has_include(<onnxruntime_c_api.h>)
#include <onnxruntime_c_api.h>
#include <pthread.h>
#if defined(__ELF__)
#pragma comment(lib, "onnxruntime")
#endif

enum { MAX_MODELS = 16, MAX_VALUES = 16, MAX_RANK = 8, MAX_NAME = 64 };

typedef struct {
    char name[MAX_NAME];
    // Null if the model can't be opened, so that it isn't tried again.
    OrtSession *session;
} model_t;

typedef struct {
    size_t count;
    OrtValue *values[MAX_VALUES];
} results_t;

// One model runs at a time: the largest needs almost 2 GB while it runs, and uses all threads.
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static const OrtApi *api;
static OrtEnv *environment;
static model_t models[MAX_MODELS];
static size_t model_count;

static bool succeeded(OrtStatus *status) {
    if (!status) return true;
    fprintf(stderr, "redroom: %s\n", api->GetErrorMessage(status));
    api->ReleaseStatus(status);
    return false;
}

static bool path_of(const char *name, char *path, size_t capacity) {
    const char *folder = getenv("REDROOM_MODELS");
    if (!folder || !*folder) return false;
    int length = snprintf(path, capacity, "%s/%s.onnx", folder, name);
    return length > 0 && (size_t)length < capacity;
}

static bool copy_name(const uint8_t *name, size_t length, char out[MAX_NAME]) {
    if (length == 0 || length >= MAX_NAME) return false;
    memcpy(out, name, length);
    out[length] = 0;
    return true;
}

static bool open_environment(uint32_t threads) {
    if (environment) return true;
    if (!api) api = OrtGetApiBase()->GetApi(ORT_API_VERSION);
    if (!api) return false;
    OrtThreadingOptions *options = nullptr;
    if (!succeeded(api->CreateThreadingOptions(&options))) return false;
    // Without spinning, waiting threads leave the processor to the rest of the app.
    bool is_ready = succeeded(api->SetGlobalIntraOpNumThreads(options, (int)threads)) && succeeded(api->SetGlobalInterOpNumThreads(options, 1))
        && succeeded(api->SetGlobalSpinControl(options, 0))
        && succeeded(api->CreateEnvWithGlobalThreadPools(ORT_LOGGING_LEVEL_ERROR, "redroom", options, &environment));
    api->ReleaseThreadingOptions(options);
    return is_ready;
}

static OrtSession *open_session(const char *name) {
    char path[4096];
    if (!path_of(name, path, sizeof path)) return nullptr;
    OrtSessionOptions *options = nullptr;
    if (!succeeded(api->CreateSessionOptions(&options))) return nullptr;
    OrtSession *session = nullptr;
    // Without the arena, the memory of a run goes back to the system after it.
    bool is_ready = succeeded(api->DisablePerSessionThreads(options)) && succeeded(api->DisableCpuMemArena(options))
        && succeeded(api->DisableMemPattern(options)) && succeeded(api->SetSessionLogSeverityLevel(options, ORT_LOGGING_LEVEL_ERROR));
    if (is_ready && !succeeded(api->CreateSession(environment, path, options, &session))) session = nullptr;
    api->ReleaseSessionOptions(options);
    return session;
}

static OrtSession *session_of(const char *name) {
    for (size_t i = 0; i < model_count; i++) if (strcmp(models[i].name, name) == 0) return models[i].session;
    if (model_count == MAX_MODELS) return nullptr;
    model_t *model = &models[model_count++];
    strcpy(model->name, name);
    model->session = open_session(name);
    return model->session;
}

typedef OrtStatus *(ORT_API_CALL *name_reader_t)(const OrtSession *, size_t, OrtAllocator *, char **);

static bool read_names(OrtSession *session, OrtAllocator *allocator, name_reader_t read, size_t count, char *names[MAX_VALUES]) {
    for (size_t i = 0; i < count; i++) if (!succeeded(read(session, i, allocator, &names[i]))) return false;
    return true;
}

static void free_names(OrtAllocator *allocator, char *names[MAX_VALUES]) {
    for (size_t i = 0; i < MAX_VALUES; i++) if (names[i]) allocator->Free(allocator, names[i]);
}

// Wraps each input without copying it. `shapes` has the rank and then the sides of each.
static bool wrap_inputs(const float *values, size_t value_count, const int64_t *shapes, size_t shape_count, size_t count, OrtValue *inputs[MAX_VALUES]) {
    OrtMemoryInfo *memory = nullptr;
    if (!succeeded(api->CreateCpuMemoryInfo(OrtDeviceAllocator, OrtMemTypeDefault, &memory))) return false;
    size_t at = 0, used = 0;
    bool is_ready = true;
    for (size_t i = 0; i < count && is_ready; i++) {
        size_t rank = at < shape_count ? (size_t)shapes[at++] : SIZE_MAX;
        is_ready = rank <= MAX_RANK && rank <= shape_count - at;
        size_t length = 1;
        for (size_t k = 0; is_ready && k < rank; k++) {
            int64_t side = shapes[at + k];
            is_ready = side >= 0 && (side == 0 || length <= value_count / (size_t)side);
            if (is_ready) length *= (size_t)side;
        }
        is_ready = is_ready && length <= value_count - used
            && succeeded(api->CreateTensorWithDataAsOrtValue(memory, (void *)(values + used), length * sizeof(float), shapes + at, rank, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &inputs[i]));
        if (is_ready) { at += rank; used += length; }
    }
    api->ReleaseMemoryInfo(memory);
    return is_ready && at == shape_count && used == value_count;
}

static results_t *run_session(OrtSession *session, const float *values, size_t value_count, const int64_t *shapes, size_t shape_count) {
    OrtAllocator *allocator = nullptr;
    size_t input_count = 0, output_count = 0;
    if (!succeeded(api->GetAllocatorWithDefaultOptions(&allocator))) return nullptr;
    if (!succeeded(api->SessionGetInputCount(session, &input_count)) || !succeeded(api->SessionGetOutputCount(session, &output_count))) return nullptr;
    if (input_count > MAX_VALUES || output_count > MAX_VALUES) return nullptr;
    results_t *results = calloc(1, sizeof *results);
    if (!results) return nullptr;
    char *input_names[MAX_VALUES] = {}, *output_names[MAX_VALUES] = {};
    OrtValue *inputs[MAX_VALUES] = {};
    bool is_done = read_names(session, allocator, api->SessionGetInputName, input_count, input_names)
        && read_names(session, allocator, api->SessionGetOutputName, output_count, output_names)
        && wrap_inputs(values, value_count, shapes, shape_count, input_count, inputs)
        && succeeded(api->Run(session, nullptr, (const char *const *)input_names, (const OrtValue *const *)inputs, input_count, (const char *const *)output_names, output_count, results->values));
    for (size_t i = 0; i < input_count; i++) if (inputs[i]) api->ReleaseValue(inputs[i]);
    free_names(allocator, input_names);
    free_names(allocator, output_names);
    if (is_done) results->count = output_count;
    else { free(results); results = nullptr; }
    return results;
}

// Whether the file of a model is there.
uint32_t redroom_vision_has(const uint8_t *name, size_t length) {
    char text[MAX_NAME], path[4096];
    if (!copy_name(name, length, text) || !path_of(text, path, sizeof path)) return 0;
    FILE *file = fopen(path, "rb");
    if (file) fclose(file);
    return file != nullptr;
}

// Runs a model on inputs that lie one after the other in `values`. Returns a `results_t *`, or 0.
// The number of threads counts for all models from the first run on.
uint64_t redroom_vision_run(
    const uint8_t *name, size_t length, uint32_t threads, const float *values, size_t value_count, const int64_t *shapes, size_t shape_count
) {
    char text[MAX_NAME];
    if (!copy_name(name, length, text)) return 0;
    pthread_mutex_lock(&lock);
    OrtSession *session = open_environment(threads) ? session_of(text) : nullptr;
    results_t *results = session ? run_session(session, values, value_count, shapes, shape_count) : nullptr;
    pthread_mutex_unlock(&lock);
    return (uint64_t)(uintptr_t)results;
}

// How many numbers a result has, or 0 if it isn't there or has another type.
uint64_t redroom_vision_length(uint64_t handle, uint32_t index) {
    const results_t *results = (results_t *)(uintptr_t)handle;
    if (!results || index >= results->count) return 0;
    OrtTensorTypeAndShapeInfo *info = nullptr;
    if (!succeeded(api->GetTensorTypeAndShape(results->values[index], &info))) return 0;
    size_t length = 0;
    ONNXTensorElementDataType type = ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
    bool is_known = succeeded(api->GetTensorElementType(info, &type)) && succeeded(api->GetTensorShapeElementCount(info, &length));
    api->ReleaseTensorTypeAndShapeInfo(info);
    return is_known && type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT ? length : 0;
}

void redroom_vision_copy(uint64_t handle, uint32_t index, float *out, size_t count) {
    uint64_t length = redroom_vision_length(handle, index);
    void *data = nullptr;
    if (length == 0 || !succeeded(api->GetTensorMutableData(((results_t *)(uintptr_t)handle)->values[index], &data))) return;
    memcpy(out, data, (count < length ? count : length) * sizeof(float));
}

void redroom_vision_close(uint64_t handle) {
    results_t *results = (results_t *)(uintptr_t)handle;
    if (!results) return;
    for (size_t i = 0; i < results->count; i++) api->ReleaseValue(results->values[i]);
    free(results);
}

#else
uint32_t redroom_vision_has(const uint8_t *name, size_t length) { return 0; }
uint64_t redroom_vision_run(
    const uint8_t *name, size_t length, uint32_t threads, const float *values, size_t value_count, const int64_t *shapes, size_t shape_count
) { return 0; }
uint64_t redroom_vision_length(uint64_t handle, uint32_t index) { return 0; }
void redroom_vision_copy(uint64_t handle, uint32_t index, float *out, size_t count) {}
void redroom_vision_close(uint64_t handle) {}
#endif
