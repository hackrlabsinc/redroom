// Lens profiles, through Lensfun. Its models use other formulas and units than `engine.LensModel`,
// so this asks Lensfun where points go and fits the formulas of the engine to the answers.
#include <math.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef struct {
    float distortion[4];
    float red_scale, blue_scale;
    float vignetting[3];
} redroom_lens_t;

#if __has_include(<lensfun/lensfun.h>)
#include <lensfun/lensfun.h>
#if defined(__ELF__)
#pragma comment(lib, "lensfun")
#endif

// Searching writes scores into the database, so only one thread may use it at a time.
static pthread_mutex_t database_lock = PTHREAD_MUTEX_INITIALIZER;
static lfDatabase *database;

static bool load_database(void) {
    static bool was_tried;
    if (!was_tried) {
        was_tried = true;
        database = lf_db_new();
        if (database && lf_db_load(database) != LF_NO_ERROR) {
            lf_db_destroy(database);
            database = nullptr;
        }
    }
    return database != nullptr;
}

enum { MAX_TERMS = 4, SAMPLES = 64 };

// Least squares for `terms` factors of `basis`, by the normal equations.
static void fit(const double basis[SAMPLES][MAX_TERMS], const double *target, int terms, float *out) {
    double m[MAX_TERMS][MAX_TERMS + 1] = {0};
    for (int s = 0; s < SAMPLES; s++) for (int i = 0; i < terms; i++) {
        for (int j = 0; j < terms; j++) m[i][j] += basis[s][i] * basis[s][j];
        m[i][terms] += basis[s][i] * target[s];
    }
    for (int i = 0; i < terms; i++) {
        int pivot = i;
        for (int r = i + 1; r < terms; r++) if (fabs(m[r][i]) > fabs(m[pivot][i])) pivot = r;
        if (fabs(m[pivot][i]) < 1e-15) return;
        for (int c = 0; c <= terms; c++) {
            double kept = m[i][c];
            m[i][c] = m[pivot][c];
            m[pivot][c] = kept;
        }
        for (int r = 0; r < terms; r++) {
            if (r == i) continue;
            double factor = m[r][i] / m[i][i];
            for (int c = i; c <= terms; c++) m[r][c] -= factor * m[i][c];
        }
    }
    for (int i = 0; i < terms; i++) out[i] = (float)(m[i][terms] / m[i][i]);
}

static void sample_model(lfModifier *modifier, int applied, uint32_t width, uint32_t height, redroom_lens_t *out) {
    double half_x = (width - 1) * 0.5, half_y = (height - 1) * 0.5;
    double unit = half_x < half_y ? half_x : half_y;
    double corner = sqrt(half_x * half_x + half_y * half_y);
    double radii[SAMPLES], sources[SAMPLES], target[SAMPLES], basis[SAMPLES][MAX_TERMS];
    double red = 0, blue = 0, weights = 0;
    for (int s = 0; s < SAMPLES; s++) {
        double share = (s + 1.0) / SAMPLES;
        float x = (float)(half_x + half_x * share), y = (float)(half_y + half_y * share);
        radii[s] = corner * share / unit;
        sources[s] = radii[s];
        float at[6] = {x, y, x, y, x, y};
        if (applied & (LF_MODIFY_DISTORTION | LF_MODIFY_TCA)) lf_modifier_apply_subpixel_geometry_distortion(modifier, x, y, 1, 1, at);
        double to[3];
        for (int c = 0; c < 3; c++) to[c] = hypot(at[c * 2] - half_x, at[c * 2 + 1] - half_y) / unit;
        sources[s] = to[1];
        if (to[1] > 0) {
            double weight = radii[s] * radii[s];
            red += to[0] / to[1] * weight;
            blue += to[2] / to[1] * weight;
            weights += weight;
        }
    }
    if ((applied & LF_MODIFY_TCA) && weights > 0) {
        out->red_scale = (float)(red / weights);
        out->blue_scale = (float)(blue / weights);
    }
    if (applied & LF_MODIFY_DISTORTION) {
        // Some models also scale the middle. That only changes the size of the result, so take it out.
        double scale = 2 * sources[0] / radii[0] - sources[1] / radii[1];
        for (int s = 0; s < SAMPLES; s++) {
            double r = radii[s] * scale;
            target[s] = sources[s] / r - 1;
            for (int i = 0; i < 4; i++) basis[s][i] = pow(r, i + 1);
        }
        fit(basis, target, 4, out->distortion);
    }
    if (applied & LF_MODIFY_VIGNETTING) {
        for (int s = 0; s < SAMPLES; s++) {
            double share = (s + 1.0) / SAMPLES;
            float pixel[3] = {1, 1, 1};
            lf_modifier_apply_color_modification(modifier, pixel, (float)(half_x + half_x * share), (float)(half_y + half_y * share), 1, 1, LF_CR_3(RED, GREEN, BLUE), sizeof pixel);
            target[s] = pixel[1] > 0 ? 1 / pixel[1] - 1 : 0;
            for (int i = 0; i < 3; i++) basis[s][i] = pow(radii[s], 2 * (i + 1));
        }
        fit(basis, target, 3, out->vignetting);
    }
}

static const char *terminated(char *out, size_t capacity, const uint8_t *text, size_t length) {
    if (length >= capacity) length = capacity - 1;
    memcpy(out, text, length);
    out[length] = 0;
    return out;
}

static const lfLens *find_lens(const lfCamera *camera, const char *name, float focal_length) {
    // Cameras with a fixed lens have a mount of their own, which starts in lowercase.
    bool is_fixed = camera->Mount && camera->Mount[0] >= 'a' && camera->Mount[0] <= 'z';
    if (!name[0] && !is_fixed) return nullptr;
    const lfLens **found = lf_db_find_lenses_hd(database, camera, nullptr, is_fixed ? nullptr : name, 0);
    const lfLens *best = nullptr;
    for (int i = 0; found && found[i] && !best; i++) {
        if (focal_length >= found[i]->MinFocal * 0.95f && focal_length <= found[i]->MaxFocal * 1.05f) best = found[i];
    }
    lf_free(found);
    return best;
}

// Returns 1 if the database has the lens. The size is that of the photo, either way up.
int32_t redroom_lens_find(const uint8_t *make, size_t make_length, const uint8_t *model, size_t model_length, const uint8_t *lens, size_t lens_length,
                          float focal_length, float aperture, uint32_t width, uint32_t height, redroom_lens_t *out) {
    *out = (redroom_lens_t){.red_scale = 1, .blue_scale = 1};
    if (focal_length <= 0 || width < 2 || height < 2) return 0;
    char make_text[128], model_text[128], lens_text[256];
    terminated(make_text, sizeof make_text, make, make_length);
    terminated(model_text, sizeof model_text, model, model_length);
    terminated(lens_text, sizeof lens_text, lens, lens_length);

    int applied = 0;
    pthread_mutex_lock(&database_lock);
    if (load_database()) {
        const lfCamera **cameras = lf_db_find_cameras_ext(database, make_text, model_text, 0);
        const lfCamera *camera = cameras ? cameras[0] : nullptr;
        const lfLens *found = camera ? find_lens(camera, lens_text, focal_length) : nullptr;
        if (found) {
            lfModifier *modifier = lf_modifier_new(found, camera->CropFactor, (int)width, (int)height);
            // Without the distance, take a far one, where most lenses darken corners the least.
            applied = lf_modifier_initialize(modifier, found, LF_PF_F32, focal_length, aperture > 0 ? aperture : 8, 1000, 1, found->Type,
                                             LF_MODIFY_TCA | LF_MODIFY_VIGNETTING | LF_MODIFY_DISTORTION, false);
            if (applied) sample_model(modifier, applied, width, height, out);
            lf_modifier_destroy(modifier);
        }
        lf_free(cameras);
    }
    pthread_mutex_unlock(&database_lock);
    return applied != 0;
}

#else
int32_t redroom_lens_find(const uint8_t *make, size_t make_length, const uint8_t *model, size_t model_length, const uint8_t *lens, size_t lens_length,
                          float focal_length, float aperture, uint32_t width, uint32_t height, redroom_lens_t *out) { return 0; }
#endif
