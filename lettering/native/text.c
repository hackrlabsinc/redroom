// Finds fonts with Fontconfig, shapes text with HarfBuzz and draws it with FreeType.
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// The style bits of `redroom_text_*`.
enum { STYLE_BOLD = 1, STYLE_ITALIC = 2 };

typedef struct {
    const uint8_t *text;
    size_t length;
    const char *family;
    uint32_t style;
    float size;
    float tracking;
} Line;

#if defined(__linux__) && __has_include(<fontconfig/fontconfig.h>)

#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_MULTIPLE_MASTERS_H
#include FT_OUTLINE_H
#include <hb-ft.h>
#include <hb.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>

__asm__(".section .deplibs,\"MS\",@llvm_dependent_libraries,1\n"
        ".asciz \"freetype\"\n.asciz \"harfbuzz\"\n.asciz \"fontconfig\"\n.previous\n");

enum { MAX_FACES = 24, MAX_RUNS = 256, MAX_AXES = 16, KEY_SIZE = 160 };

typedef struct {
    char key[KEY_SIZE];
    FT_Face face;
    hb_font_t *shaper;
    uint64_t used;
} LoadedFace;

typedef struct {
    size_t start, end;
    LoadedFace *font;
    bool is_rtl;
} Run;

typedef void (*GlyphVisitor)(LoadedFace *font, uint32_t glyph, float x, float y, void *context);

// FreeType allows one user of a library at a time.
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static FT_Library library;
static LoadedFace faces[MAX_FACES];
static uint64_t turn;

// Reads variations such as "wght=700,slnt=-10" and applies them to a variable font.
static void apply_variations(FT_Face face, const char *variations) {
    FT_MM_Var *axes = NULL;
    if (!variations || FT_Get_MM_Var(face, &axes) != 0) return;
    FT_Fixed values[MAX_AXES];
    FT_UInt count = axes->num_axis < MAX_AXES ? axes->num_axis : MAX_AXES;
    for (FT_UInt i = 0; i < count; i++) {
        values[i] = axes->axis[i].def;
        char tag[6] = {(char)(axes->axis[i].tag >> 24), (char)(axes->axis[i].tag >> 16), (char)(axes->axis[i].tag >> 8),
                       (char)axes->axis[i].tag, '=', 0};
        const char *found = strstr(variations, tag);
        if (found) values[i] = (FT_Fixed)(strtod(found + 5, NULL) * 65536.0);
    }
    FT_Set_Var_Design_Coordinates(face, count, values);
    FT_Done_MM_Var(library, axes);
}

static bool load_match(FcPattern *match, LoadedFace *slot) {
    FcChar8 *file = NULL, *variations = NULL;
    int index = 0;
    if (FcPatternGetString(match, FC_FILE, 0, &file) != FcResultMatch) return false;
    FcPatternGetInteger(match, FC_INDEX, 0, &index);
    if (index < 0 || FT_New_Face(library, (const char *)file, index, &slot->face) != 0) return false;
    if (FcPatternGetString(match, FC_FONT_VARIATIONS, 0, &variations) == FcResultMatch) apply_variations(slot->face, (const char *)variations);
    slot->shaper = hb_ft_font_create_referenced(slot->face);
    hb_ft_font_set_load_flags(slot->shaper, FT_LOAD_NO_HINTING | FT_LOAD_NO_BITMAP);
    return true;
}

static LoadedFace *oldest_slot(void) {
    LoadedFace *oldest = &faces[0];
    for (int i = 0; i < MAX_FACES; i++) {
        if (!faces[i].face) return &faces[i];
        if (faces[i].used < oldest->used) oldest = &faces[i];
    }
    hb_font_destroy(oldest->shaper);
    FT_Done_Face(oldest->face);
    memset(oldest, 0, sizeof *oldest);
    return oldest;
}

// The font for `line`, or the closest one that has `needed` if that isn't 0.
static LoadedFace *find_face(const Line *line, uint32_t needed) {
    char key[KEY_SIZE];
    snprintf(key, sizeof key, "%u/%x/%s", (unsigned)line->style, (unsigned)needed, line->family);
    for (int i = 0; i < MAX_FACES; i++) {
        if (faces[i].face && strcmp(faces[i].key, key) == 0) {
            faces[i].used = ++turn;
            return &faces[i];
        }
    }
    FcPattern *wanted = FcPatternBuild(
        NULL, FC_FAMILY, FcTypeString, line->family, FC_WEIGHT, FcTypeInteger, line->style & STYLE_BOLD ? FC_WEIGHT_BOLD : FC_WEIGHT_REGULAR,
        FC_SLANT, FcTypeInteger, line->style & STYLE_ITALIC ? FC_SLANT_ITALIC : FC_SLANT_ROMAN, FC_SCALABLE, FcTypeBool, FcTrue,
        FC_COLOR, FcTypeBool, FcFalse, (char *)NULL);
    if (!wanted) return NULL;
    if (needed) {
        FcCharSet *characters = FcCharSetCreate();
        FcCharSetAddChar(characters, needed);
        FcPatternAddCharSet(wanted, FC_CHARSET, characters);
        FcCharSetDestroy(characters);
    }
    FcConfigSubstitute(NULL, wanted, FcMatchPattern);
    FcDefaultSubstitute(wanted);
    FcResult result;
    FcPattern *match = FcFontMatch(NULL, wanted, &result);
    LoadedFace *slot = NULL;
    if (match) {
        slot = oldest_slot();
        if (load_match(match, slot)) {
            memcpy(slot->key, key, sizeof key);
            slot->used = ++turn;
        } else slot = NULL;
        FcPatternDestroy(match);
    }
    FcPatternDestroy(wanted);
    return slot;
}

static uint32_t next_character(const uint8_t *text, size_t length, size_t *at) {
    FcChar32 character = 0;
    int size = FcUtf8ToUcs4(text + *at, &character, (int)(length - *at));
    *at += size > 0 ? (size_t)size : 1;
    return size > 0 ? character : 0xFFFD;
}

// 1 for left to right, -1 for right to left, and 0 for spaces, digits and signs, which follow what is before them.
static int direction_of(uint32_t character) {
    hb_unicode_funcs_t *unicode = hb_unicode_funcs_get_default();
    hb_script_t script = hb_unicode_script(unicode, character);
    if (script == HB_SCRIPT_COMMON || script == HB_SCRIPT_INHERITED || script == HB_SCRIPT_UNKNOWN) return 0;
    return hb_script_get_horizontal_direction(script) == HB_DIRECTION_RTL ? -1 : 1;
}

// Splits the line where the font or direction changes. The runs are in the order they are drawn.
static int split_runs(const Line *line, Run *runs) {
    LoadedFace *main_face = find_face(line, 0);
    if (!main_face) return 0;
    int count = 0;
    int base = 0;
    int direction = 1;
    for (size_t at = 0; at < line->length;) {
        size_t start = at;
        uint32_t character = next_character(line->text, line->length, &at);
        int own = direction_of(character);
        if (own != 0) direction = own;
        if (base == 0) base = own;
        LoadedFace *font = main_face;
        if (own == 0 && count > 0 && FT_Get_Char_Index(runs[count - 1].font->face, character)) font = runs[count - 1].font;
        else if (!FT_Get_Char_Index(main_face->face, character)) {
            LoadedFace *other = find_face(line, character);
            if (other && FT_Get_Char_Index(other->face, character)) font = other;
        }
        bool is_rtl = direction < 0;
        if (count > 0 && runs[count - 1].font == font && runs[count - 1].is_rtl == is_rtl) {
            runs[count - 1].end = at;
            continue;
        }
        if (count == MAX_RUNS) break;
        runs[count++] = (Run){start, at, font, is_rtl};
    }
    if (base < 0) {
        for (int i = 0; i < count / 2; i++) {
            Run swapped = runs[i];
            runs[i] = runs[count - 1 - i];
            runs[count - 1 - i] = swapped;
        }
    }
    return count;
}

// Calls `visit` for each glyph, and returns how far the line goes.
static float visit_line(const Line *line, GlyphVisitor visit, void *context) {
    static Run runs[MAX_RUNS];
    int count = split_runs(line, runs);
    float x = 0;
    hb_buffer_t *buffer = hb_buffer_create();
    for (int i = 0; i < count; i++) {
        LoadedFace *font = runs[i].font;
        FT_Set_Char_Size(font->face, 0, (FT_F26Dot6)(line->size * 64.0f + 0.5f), 72, 72);
        hb_ft_font_changed(font->shaper);
        hb_buffer_clear_contents(buffer);
        hb_buffer_add_utf8(buffer, (const char *)line->text, (int)line->length, (unsigned)runs[i].start, (int)(runs[i].end - runs[i].start));
        hb_buffer_guess_segment_properties(buffer);
        hb_buffer_set_direction(buffer, runs[i].is_rtl ? HB_DIRECTION_RTL : HB_DIRECTION_LTR);
        hb_shape(font->shaper, buffer, NULL, 0);
        unsigned glyphs = 0;
        const hb_glyph_info_t *infos = hb_buffer_get_glyph_infos(buffer, &glyphs);
        const hb_glyph_position_t *positions = hb_buffer_get_glyph_positions(buffer, &glyphs);
        for (unsigned g = 0; g < glyphs; g++) {
            if (visit) visit(font, infos[g].codepoint, x + (float)positions[g].x_offset / 64.0f, (float)positions[g].y_offset / 64.0f, context);
            x += (float)positions[g].x_advance / 64.0f;
            if (positions[g].x_advance != 0) x += line->tracking;
        }
    }
    hb_buffer_destroy(buffer);
    return x;
}

typedef struct {
    uint8_t *pixels;
    int64_t width, height;
    float x, baseline;
} Target;

// Adds the coverage of a glyph to the target.
static void draw_glyph(LoadedFace *font, uint32_t glyph, float x, float y, void *context) {
    Target *target = context;
    FT_Face face = font->face;
    if (FT_Load_Glyph(face, glyph, FT_LOAD_NO_HINTING | FT_LOAD_NO_BITMAP) != 0 || face->glyph->format != FT_GLYPH_FORMAT_OUTLINE) return;
    float left = target->x + x, down = target->baseline - y;
    int64_t whole_left = (int64_t)(left < 0 ? left - 1 : left), whole_down = (int64_t)(down < 0 ? down - 1 : down);
    FT_Outline_Translate(&face->glyph->outline, (FT_Pos)((left - (float)whole_left) * 64.0f), (FT_Pos)(((float)whole_down - down) * 64.0f));
    if (FT_Render_Glyph(face->glyph, FT_RENDER_MODE_NORMAL) != 0) return;
    const FT_Bitmap *bitmap = &face->glyph->bitmap;
    for (int64_t row = 0; row < bitmap->rows; row++) {
        int64_t to_y = whole_down - face->glyph->bitmap_top + row;
        if (to_y < 0 || to_y >= target->height) continue;
        const uint8_t *from = bitmap->buffer + row * bitmap->pitch;
        uint8_t *to = target->pixels + to_y * target->width;
        for (int64_t column = 0; column < bitmap->width; column++) {
            int64_t to_x = whole_left + face->glyph->bitmap_left + column;
            if (to_x < 0 || to_x >= target->width) continue;
            uint32_t sum = to[to_x] + (uint32_t)from[column];
            to[to_x] = sum > 255 ? 255 : (uint8_t)sum;
        }
    }
}

static bool start(void) { return library || (FT_Init_FreeType(&library) == 0 && FcInit()); }

static float measure_line(const Line *line, float *ascent, float *descent) {
    float advance = 0;
    pthread_mutex_lock(&lock);
    if (start()) {
        LoadedFace *face = find_face(line, 0);
        if (face) {
            float unit = line->size / (float)face->face->units_per_EM;
            *ascent = (float)face->face->ascender * unit;
            *descent = -(float)face->face->descender * unit;
        }
        advance = visit_line(line, NULL, NULL);
    }
    pthread_mutex_unlock(&lock);
    return advance;
}

static void draw_line(const Line *line, Target *target) {
    pthread_mutex_lock(&lock);
    if (start()) visit_line(line, draw_glyph, target);
    pthread_mutex_unlock(&lock);
}

static int compare_names(const void *a, const void *b) { return strcasecmp(*(char *const *)a, *(char *const *)b); }

// Writes the names of all families with outlines, sorted, each followed by a newline.
static size_t list_families(uint8_t *out, size_t capacity) {
    if (!FcInit()) return 0;
    FcPattern *any = FcPatternBuild(NULL, FC_SCALABLE, FcTypeBool, FcTrue, FC_COLOR, FcTypeBool, FcFalse, (char *)NULL);
    FcObjectSet *fields = FcObjectSetBuild(FC_FAMILY, (char *)NULL);
    FcFontSet *fonts = FcFontList(NULL, any, fields);
    size_t length = 0;
    if (fonts) {
        char **names = calloc((size_t)fonts->nfont + 1, sizeof *names);
        size_t count = 0;
        for (int i = 0; names && i < fonts->nfont; i++) {
            FcChar8 *name = NULL;
            if (FcPatternGetString(fonts->fonts[i], FC_FAMILY, 0, &name) == FcResultMatch && name[0] != '.') names[count++] = (char *)name;
        }
        if (names) qsort(names, count, sizeof *names, compare_names);
        for (size_t i = 0; i < count; i++) {
            size_t size = strlen(names[i]);
            if ((i > 0 && strcmp(names[i], names[i - 1]) == 0) || length + size + 1 > capacity) continue;
            memcpy(out + length, names[i], size);
            length += size;
            out[length++] = '\n';
        }
        free(names);
        FcFontSetDestroy(fonts);
    }
    FcObjectSetDestroy(fields);
    FcPatternDestroy(any);
    return length;
}

#else
#error "Drawing text into photos needs Fontconfig, FreeType and HarfBuzz, which this system doesn't have yet."
#endif

// `family` ends with a zero byte. Returns how far the line goes.
float redroom_text_measure(
    const uint8_t *text, size_t length, const uint8_t *family, size_t family_length, uint32_t style, float size, float tracking,
    float *ascent, float *descent) {
    (void)family_length;
    Line line = {text, length, (const char *)family, style, size, tracking};
    return measure_line(&line, ascent, descent);
}

// Adds the coverage of the line to `pixels`, one byte for each.
void redroom_text_draw(
    const uint8_t *text, size_t length, const uint8_t *family, size_t family_length, uint32_t style, float size, float tracking,
    float x, float baseline, uint8_t *pixels, size_t pixels_length, uint64_t width) {
    (void)family_length;
    if (width == 0) return;
    Line line = {text, length, (const char *)family, style, size, tracking};
    Target target = {pixels, (int64_t)width, (int64_t)(pixels_length / width), x, baseline};
    draw_line(&line, &target);
}

uint64_t redroom_text_families(uint8_t *out, size_t capacity) { return list_families(out, capacity); }
