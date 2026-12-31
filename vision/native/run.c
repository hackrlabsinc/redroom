// Runs ONNX models on the CPU, through ONNX Runtime. Models are files in the folder that the
// environment variable REDROOM_MODELS names. Each stays open until nobody used it for a while.
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if __has_include(<onnxruntime_c_api.h>)
#include <onnxruntime_c_api.h>
#include <pthread.h>
#if defined(__ELF__)
#pragma comment(lib, "onnxruntime")
#endif

enum { MAX_MODELS = 16, MAX_VALUES = 16, MAX_RANK = 8, MAX_NAME = 64 };

typedef struct {
    char name[MAX_NAME];
    // Null if the model is closed.
    OrtSession *session;
    // So that a damaged model isn't tried again.
    bool is_damaged;
    time_t last_use;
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
static uint32_t thread_count;

// Who may start the next search. `lock` alone would let those in that nobody waits for.
static pthread_mutex_t turn_lock = PTHREAD_MUTEX_INITIALIZER;
static bool is_later_running, is_stopped;
static uint32_t now_count;
static uint64_t last_now;

// Someone who looks at a photo often needs several searches, one after the other.
static const uint64_t REST_NS = 200000000;

// Returns whether a search that nobody waits for may start.
uint32_t redroom_vision_begin_later(uint64_t now) {
    pthread_mutex_lock(&turn_lock);
    bool can_start = !is_later_running && now_count == 0 && (last_now == 0 || now >= last_now + REST_NS);
    if (can_start) is_later_running = true;
    pthread_mutex_unlock(&turn_lock);
    return can_start;
}

void redroom_vision_end_later(void) {
    pthread_mutex_lock(&turn_lock);
    is_later_running = false;
    pthread_mutex_unlock(&turn_lock);
}

void redroom_vision_begin_now(void) {
    pthread_mutex_lock(&turn_lock);
    now_count++;
    pthread_mutex_unlock(&turn_lock);
}

void redroom_vision_end_now(uint64_t now) {
    pthread_mutex_lock(&turn_lock);
    now_count--;
    last_now = now;
    pthread_mutex_unlock(&turn_lock);
}

void redroom_vision_stop(void) {
    pthread_mutex_lock(&turn_lock);
    is_stopped = true;
    pthread_mutex_unlock(&turn_lock);
}

uint32_t redroom_vision_is_stopped(void) {
    pthread_mutex_lock(&turn_lock);
    bool result = is_stopped;
    pthread_mutex_unlock(&turn_lock);
    return result;
}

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
    thread_count = threads;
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

// OpenVINO runs these models two to five times as fast as ONNX Runtime does by itself, on any x86-64
// processor. It takes longer to open one, so small models are better off without it, and the subject's
// isn't faster with it but needs 5 GB.
static bool suits_openvino(const char *name) {
    return strcmp(name, "sky") == 0 || strcmp(name, "depth") == 0 || strcmp(name, "object-view") == 0;
}

static bool has_openvino(void) {
    char **providers = nullptr;
    int count = 0;
    if (!succeeded(api->GetAvailableProviders(&providers, &count))) return false;
    bool is_there = false;
    for (int i = 0; i < count; i++) if (strcmp(providers[i], "OpenVINOExecutionProvider") == 0) is_there = true;
    if (!succeeded(api->ReleaseAvailableProviders(providers, count))) return false;
    return is_there;
}

static bool use_openvino(OrtSessionOptions *options) {
    char config[128];
    snprintf(config, sizeof config, "{\"CPU\":{\"INFERENCE_NUM_THREADS\":\"%u\",\"INFERENCE_PRECISION_HINT\":\"f32\"}}", thread_count);
    const char *keys[] = {"device_type", "load_config"};
    const char *values[] = {"CPU", config};
    return succeeded(api->SessionOptionsAppendExecutionProvider_OpenVINO_V2(options, keys, values, 2));
}

static bool use_processor(OrtSessionOptions *options, const char *name) {
    if (!succeeded(api->DisablePerSessionThreads(options)) || !succeeded(api->DisableMemPattern(options))) return false;
    // The last level changes how pixels lie in memory, which costs the subject's model more than it saves.
    return strcmp(name, "subject") != 0 || succeeded(api->SetSessionGraphOptimizationLevel(options, ORT_ENABLE_EXTENDED));
}

static OrtSession *open_session(const char *name, bool with_openvino) {
    char path[4096];
    if (!path_of(name, path, sizeof path)) return nullptr;
    OrtSessionOptions *options = nullptr;
    if (!succeeded(api->CreateSessionOptions(&options))) return nullptr;
    OrtSession *session = nullptr;
    bool is_ready = succeeded(api->SetSessionLogSeverityLevel(options, ORT_LOGGING_LEVEL_ERROR))
        && (with_openvino ? use_openvino(options) : use_processor(options, name));
    if (is_ready && !succeeded(api->CreateSession(environment, path, options, &session))) session = nullptr;
    api->ReleaseSessionOptions(options);
    return session;
}

static model_t *model_called(const char *name) {
    for (size_t i = 0; i < model_count; i++) if (strcmp(models[i].name, name) == 0) return &models[i];
    if (model_count == MAX_MODELS) return nullptr;
    model_t *model = &models[model_count++];
    strcpy(model->name, name);
    return model;
}

static OrtSession *session_of(const char *name) {
    model_t *model = model_called(name);
    if (!model) return nullptr;
    model->last_use = time(nullptr);
    if (model->session || model->is_damaged) return model->session;
    if (suits_openvino(name) && has_openvino()) model->session = open_session(name, true);
    if (!model->session) model->session = open_session(name, false);
    model->is_damaged = !model->session;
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

// Reusing memory during a run saves the subject a third of its time. This gives it back afterwards.
static OrtRunOptions *frugal_run(void) {
    OrtRunOptions *options = nullptr;
    if (!succeeded(api->CreateRunOptions(&options))) return nullptr;
    if (succeeded(api->AddRunConfigEntry(options, "memory.enable_memory_arena_shrinkage", "cpu:0"))) return options;
    api->ReleaseRunOptions(options);
    return nullptr;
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
    OrtRunOptions *options = frugal_run();
    bool is_done = read_names(session, allocator, api->SessionGetInputName, input_count, input_names)
        && read_names(session, allocator, api->SessionGetOutputName, output_count, output_names)
        && wrap_inputs(values, value_count, shapes, shape_count, input_count, inputs)
        && succeeded(api->Run(session, options, (const char *const *)input_names, (const OrtValue *const *)inputs, input_count, (const char *const *)output_names, output_count, results->values));
    for (size_t i = 0; i < input_count; i++) if (inputs[i]) api->ReleaseValue(inputs[i]);
    if (options) api->ReleaseRunOptions(options);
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

// Opens a model, so that its first run doesn't have to. Returns whether it is open.
uint32_t redroom_vision_open(const uint8_t *name, size_t length, uint32_t threads) {
    char text[MAX_NAME];
    if (!copy_name(name, length, text)) return 0;
    pthread_mutex_lock(&lock);
    bool is_open = open_environment(threads) && session_of(text);
    pthread_mutex_unlock(&lock);
    return is_open;
}

// Closes the models that nobody used for so many seconds. Returns how many stay open.
uint32_t redroom_vision_close_unused(uint32_t seconds) {
    uint32_t open_count = 0;
    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < model_count; i++) {
        if (!models[i].session) continue;
        if (time(nullptr) - models[i].last_use < (time_t)seconds) { open_count++; continue; }
        api->ReleaseSession(models[i].session);
        models[i].session = nullptr;
    }
    pthread_mutex_unlock(&lock);
    return open_count;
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

// Copies the numbers of a result from the one at `from` on.
void redroom_vision_copy(uint64_t handle, uint32_t index, uint64_t from, float *out, size_t count) {
    uint64_t length = redroom_vision_length(handle, index);
    void *data = nullptr;
    if (from >= length || !succeeded(api->GetTensorMutableData(((results_t *)(uintptr_t)handle)->values[index], &data))) return;
    memcpy(out, (const float *)data + from, (count < length - from ? count : length - from) * sizeof(float));
}

void redroom_vision_close(uint64_t handle) {
    results_t *results = (results_t *)(uintptr_t)handle;
    if (!results) return;
    for (size_t i = 0; i < results->count; i++) api->ReleaseValue(results->values[i]);
    free(results);
}

#else
uint32_t redroom_vision_begin_later(uint64_t now) { return 1; }
void redroom_vision_end_later(void) {}
void redroom_vision_begin_now(void) {}
void redroom_vision_end_now(uint64_t now) {}
void redroom_vision_stop(void) {}
uint32_t redroom_vision_is_stopped(void) { return 0; }
uint32_t redroom_vision_open(const uint8_t *name, size_t length, uint32_t threads) { return 0; }
uint32_t redroom_vision_close_unused(uint32_t seconds) { return 0; }
uint32_t redroom_vision_has(const uint8_t *name, size_t length) { return 0; }
uint64_t redroom_vision_run(
    const uint8_t *name, size_t length, uint32_t threads, const float *values, size_t value_count, const int64_t *shapes, size_t shape_count
) { return 0; }
uint64_t redroom_vision_length(uint64_t handle, uint32_t index) { return 0; }
void redroom_vision_copy(uint64_t handle, uint32_t index, uint64_t from, float *out, size_t count) {}
void redroom_vision_close(uint64_t handle) {}
#endif
