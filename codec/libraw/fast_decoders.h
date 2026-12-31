// Faster versions of LibRaw's most common decoders, which flake.nix adds to LibRaw. LibRaw reads each
// byte through a virtual call, on one thread. These keep the compressed data in memory and use all
// threads. Each gives the same numbers as LibRaw's own decoder, or gives up: `load` then returns
// false, and LibRaw decodes the file itself, with its own handling of damaged files.
#pragma once
#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>
#if defined(LIBRAW_USE_OPENMP)
#include <omp.h>
#endif
#if defined(__linux__)
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace fast {

inline int thread_count() {
#if defined(LIBRAW_USE_OPENMP)
    return omp_get_max_threads();
#else
    return 1;
#endif
}

// Asks for large pages in memory that nothing has written to yet. Linux clears each page on its first
// use, which takes longer than decoding if there are thousands of small ones.
inline void prefer_large_pages(void *memory, size_t length) {
#if defined(__linux__) && defined(MADV_HUGEPAGE)
    const uintptr_t page = (uintptr_t)sysconf(_SC_PAGESIZE), from = ((uintptr_t)memory + page - 1) / page * page, to = (uintptr_t)memory + length;
    if (length >= 8 << 20) madvise((void *)from, to - from, MADV_HUGEPAGE);
#endif
}

struct free_bytes { void operator()(uint8_t *bytes) const { free(bytes); } };

// Bytes in memory, with zeros after the end so that readers may load a few too many.
struct bytes_t {
    static constexpr size_t PADDING = 32;
    std::unique_ptr<uint8_t, free_bytes> data;
    size_t size = 0;

    bool allocate(size_t length) {
        data.reset((uint8_t *)malloc(length + PADDING));
        if (!data) return false;
        prefer_large_pages(data.get(), length);
        shorten(length);
        return true;
    }

    void shorten(size_t length) {
        size = length;
        memset(data.get() + length, 0, PADDING);
    }
};

// Compilers don't always make one load of a loop over bytes, and this is what decoders do the most.
inline uint64_t load_big(const uint8_t *from) {
    uint64_t v;
    memcpy(&v, from, sizeof v);
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    v = __builtin_bswap64(v);
#endif
    return v;
}

inline uint32_t load_little(const uint8_t *from) { return from[0] | from[1] << 8 | from[2] << 16 | (uint32_t)from[3] << 24; }

// Reads bits from the highest to the lowest. The next ones are at the top of `window`.
struct reader_t {
    const uint8_t *bytes;
    size_t size, at;
    uint64_t window = 0;
    int left = 0;
    bool is_over = false;

    reader_t(const bytes_t &from, uint64_t bit) : bytes(from.data.get()), size(from.size) { move_to(bit); }

    void move_to(uint64_t bit) {
        is_over |= bit > (uint64_t)size * 8;
        at = std::min<size_t>(bit >> 3, size);
        window = 0;
        left = 0;
        fill();
        skip(bit & 7);
    }

    // Leaves at least 56 bits in `window`.
    void fill() {
        window |= load_big(bytes + at) >> left;
        at += (63 - left) >> 3;
        left |= 56;
        if (at > size + 16) {
            at = size;
            is_over = true;
        }
    }

    void skip(int count) {
        window <<= count;
        left -= count;
    }

    // `count` is from 1 to 32.
    uint32_t take(int count) {
        uint32_t v = (uint32_t)(window >> (64 - count));
        skip(count);
        return v;
    }

    uint64_t bit() const { return at * 8 - left; }
    bool is_past_end() const { return is_over || bit() > (uint64_t)size * 8; }
};

// A table of `LibRaw::make_decoder`: the number of bits to look at, and for each number that these
// can have, the length of the code that it starts with and what the code stands for.
using codes_t = std::vector<ushort>;

// How a code says the difference between two pixels.
enum class code_kind { JPEG, OLD_DNG_JPEG, NIKON };

// Finds the next difference with one look into a table, if its code and its bits are short enough.
class difference_table {
    static constexpr int BITS = 13;
    int32_t entries[1 << BITS];
    const codes_t &codes;
    code_kind kind;

    // The difference for the top bits of `window`, and how many of them it takes, or 0 for no code.
    int32_t look_up(uint64_t window, int &taken) const {
        ushort entry = codes[1 + (window >> (64 - codes[0]))];
        int length = entry >> 8, symbol = entry & 0xff;
        taken = length;
        if (!length) return 0;
        window <<= length;
        int shift = 0;
        if (kind == code_kind::NIKON) {
            shift = symbol >> 4;
            symbol &= 15;
        } else if (symbol == 16 && kind == code_kind::JPEG) {
            return -32768;
        }
        int count = symbol - shift;
        if (symbol > 16 || count < 0) {
            taken = 0;
            return 0;
        }
        taken += count;
        int bits = count ? (int)(window >> (64 - count)) : 0;
        int difference = kind == code_kind::NIKON ? ((bits << 1) + 1) << shift >> 1 : bits;
        if (symbol > 0 && !(difference & (1 << (symbol - 1)))) difference -= (1 << symbol) - (kind == code_kind::NIKON ? !shift : 1);
        return difference;
    }

public:
    // `codes` has to outlive this.
    difference_table(const codes_t &codes, code_kind kind) : codes(codes), kind(kind) {
        for (uint64_t i = 0; i < 1 << BITS; i++) {
            int taken;
            int32_t difference = look_up(i << (64 - BITS), taken);
            entries[i] = taken <= BITS ? difference * 256 + taken : 0;
        }
    }

    // Takes up to 32 bits. The reader needs 32 of them, or 13 if `may_fill` lets this get more. Bits
    // that aren't a code count as one bit, so that a reader in the wrong place moves on.
    int32_t next(reader_t &reader, bool &is_broken) const {
        int32_t entry = entries[reader.window >> (64 - BITS)];
        if (__builtin_expect((entry & 0xff) != 0, 1)) {
            reader.skip(entry & 0xff);
            return entry >> 8;
        }
        reader.fill();
        int taken;
        int32_t difference = look_up(reader.window, taken);
        is_broken |= !taken;
        reader.skip(taken ? taken : 1);
        return difference;
    }
};

// A stream of differences: `width` for each of `height` rows. The numbers of a row belong to
// `colors` in turn, and each is the difference to the last one of its color.
struct stream_t {
    const bytes_t &bytes;
    size_t width, height;
    int colors;
    // One for each color.
    std::vector<const difference_table *> tables;
};

// Decodes a row whose first numbers start from 0.
template <int COLORS> void decode_row_of(const stream_t &stream, reader_t &reader, ushort *out, bool &is_broken) {
    const difference_table *tables[COLORS];
    std::copy_n(stream.tables.begin(), COLORS, tables);
    ushort last[COLORS] = {};
    size_t x = 0;
    for (; x + COLORS <= stream.width; x += COLORS) {
        for (int c = 0; c < COLORS; c++) {
            // One filling is enough for two.
            if (c % 2 == 0) reader.fill();
            out[x + c] = last[c] += (ushort)tables[c]->next(reader, is_broken);
        }
    }
    for (int c = 0; x < stream.width; x++, c++) {
        reader.fill();
        out[x] = last[c] + (ushort)tables[c]->next(reader, is_broken);
    }
}

inline void decode_row(const stream_t &stream, reader_t &reader, ushort *out, bool &is_broken) {
    switch (stream.colors) {
    case 1: return decode_row_of<1>(stream, reader, out, is_broken);
    case 2: return decode_row_of<2>(stream, reader, out, is_broken);
    case 3: return decode_row_of<3>(stream, reader, out, is_broken);
    default: return decode_row_of<4>(stream, reader, out, is_broken);
    }
}

// Where threads start: the number at `index` starts at `bit`.
struct start_t { uint64_t index, bit; };

// Codes have different lengths, so nobody knows where the middle of a stream has the start of one.
// But a reader that starts anywhere soon hits a real start by chance, and is right from there on.
// So each thread reads a part from a guess, and notes where its first codes start. Then this walks
// into each part from the end of the one before until both agree, which also counts the numbers.
inline std::vector<start_t> find_starts(const stream_t &stream) {
    constexpr size_t NOTED = 2048;
    constexpr uint64_t SMALLEST = 65536;
    struct part_t {
        std::vector<uint64_t> noted;
        uint64_t end, count;
        size_t phase;
    };
    const uint64_t bytes = stream.bytes.size, total = (uint64_t)stream.width * stream.height;
    const int count = (int)std::max<uint64_t>(std::min<uint64_t>(bytes / SMALLEST, thread_count() * 2), 1);
    // Which color comes next only matters where the colors have different codes.
    const bool is_same = std::all_of(stream.tables.begin(), stream.tables.end(), [&](auto table) { return table == stream.tables[0]; });
    const size_t phases = is_same ? 1 : stream.colors;
    auto from = [&](int part) { return bytes * part / count * 8; };

    std::vector<part_t> parts(count);
    for (part_t &part : parts) part.noted.reserve(NOTED);
#pragma omp parallel for schedule(dynamic)
    for (int i = 1; i < count; i++) {
        part_t &part = parts[i];
        const uint64_t to = from(i + 1);
        reader_t reader(stream.bytes, from(i));
        bool is_broken = false;
        uint64_t n = 0;
        size_t phase = 0;
        for (uint64_t bit; (bit = reader.bit()) < to && !reader.is_over; n++) {
            if (part.noted.size() < NOTED) part.noted.push_back(bit * phases + phase);
            reader.fill();
            stream.tables[phase]->next(reader, is_broken);
            if (++phase == phases) phase = 0;
        }
        part.end = reader.bit();
        part.count = n;
        part.phase = phase;
    }

    std::vector<start_t> starts{{0, 0}};
    uint64_t index = 0, bit = 0;
    size_t phase = 0;
    for (int i = 0; i < count && index < total; i++) {
        if (i) starts.push_back({index, bit});
        const part_t &part = parts[i];
        const uint64_t to = from(i + 1);
        reader_t reader(stream.bytes, bit);
        bool is_broken = false;
        size_t noted = 0;
        while ((bit = reader.bit()) < to && !reader.is_over && index < total) {
            const uint64_t here = bit * phases + phase;
            while (noted < part.noted.size() && part.noted[noted] < here) noted++;
            if (noted < part.noted.size() && part.noted[noted] == here) {
                index += part.count - noted;
                bit = part.end;
                phase = part.phase;
                break;
            }
            reader.fill();
            stream.tables[phase]->next(reader, is_broken);
            if (++phase == phases) phase = 0;
            index++;
        }
    }
    return starts;
}

// Decodes a stream to `out`, which has `width` numbers for each row. The first number of each color
// in a row is the difference to the row `step` above it, or to `initial`, which has `colors`
// numbers for each of the first `step` rows. Returns false if the data is broken or ends early.
inline bool decode_stream(const stream_t &stream, const ushort *initial, int step, ushort *out) {
    const std::vector<start_t> starts = find_starts(stream);
    const size_t width = stream.width, height = stream.height;
    const int colors = stream.colors, count = (int)starts.size();
    bool is_broken = false;
#pragma omp parallel for schedule(dynamic) reduction(|| : is_broken)
    for (int i = 0; i < count; i++) {
        // Each part decodes the rows that start in it, and the last one to its end.
        size_t row = (starts[i].index + width - 1) / width;
        const size_t end = i + 1 < count ? std::min<size_t>((starts[i + 1].index + width - 1) / width, height) : height;
        if (row >= end) continue;
        reader_t reader(stream.bytes, starts[i].bit);
        bool is_bad = false;
        for (uint64_t index = starts[i].index; index < (uint64_t)row * width; index++) {
            reader.fill();
            stream.tables[index % width % colors]->next(reader, is_bad);
        }
        for (; row < end && !is_bad && !reader.is_over; row++) decode_row(stream, reader, out + row * width, is_bad);
        is_broken = is_broken || is_bad || reader.is_past_end();
    }
    if (is_broken) return false;

    std::vector<ushort> bases(height * colors);
    for (size_t row = 0; row < height; row++) for (int c = 0; c < colors; c++) {
        const bool is_first = row < (size_t)step;
        bases[row * colors + c] = is_first ? initial[row * colors + c] : bases[(row - step) * colors + c] + out[(row - step) * width + c];
    }
#pragma omp parallel for
    for (int row = 0; row < (int)height; row++) {
        ushort *line = out + row * width;
        const ushort *base = &bases[row * colors];
        if (colors == 2) {
            const uint32_t both = base[0] | (uint32_t)base[1] << 16;
            ushort pair[2];
            memcpy(pair, &both, sizeof pair);
            for (size_t x = 0; x < width; x++) line[x] += pair[x & 1];
        } else {
            for (size_t x = 0; x < width; x++) line[x] += base[x % colors];
        }
    }
    return true;
}

// The data of a JPEG scan, without the zeros that JPEG puts after each 0xff, up to the next marker.
inline bool read_scan(const uint8_t *from, size_t length, bool is_parallel, bytes_t &out) {
    constexpr size_t PIECE = 1 << 18;
    const int count = is_parallel ? (int)((length + PIECE - 1) / PIECE) : 1;
    const size_t piece = is_parallel ? PIECE : length;
    // How many bytes each piece keeps, and where it has a marker.
    std::vector<size_t> kept(count), marker(count, length);
    auto keep = [&](int i, size_t end, uint8_t *to) {
        size_t n = 0, at = i * piece;
        const size_t stop = std::min(at + piece, end);
        if (at && at < stop && from[at - 1] == 0xff) at++;
        while (at < stop) {
            const uint8_t *found = (const uint8_t *)memchr(from + at, 0xff, stop - at);
            const size_t run = found ? found - (from + at) : stop - at;
            const bool is_marker = found && (at + run + 1 >= length || from[at + run + 1] != 0);
            const size_t bytes = run + (found && !is_marker);
            if (to) memcpy(to + n, from + at, bytes);
            n += bytes;
            at += bytes;
            if (is_marker) {
                marker[i] = at;
                break;
            }
            if (found) at++;
        }
        return n;
    };
#pragma omp parallel for if (is_parallel)
    for (int i = 0; i < count; i++) kept[i] = keep(i, length, nullptr);
    int used = 0;
    size_t total = 0;
    std::vector<size_t> starts(count);
    while (used < count) {
        starts[used] = total;
        total += kept[used];
        if (marker[used++] < length) break;
    }
    if (!out.allocate(total)) return false;
#pragma omp parallel for if (is_parallel)
    for (int i = 0; i < used; i++) keep(i, length, out.data.get() + starts[i]);
    return true;
}

struct jpeg_t {
    int width, height, colors, bits, predictor;
    // One for each color.
    std::vector<codes_t> codes;
    code_kind kind;

    size_t row_size() const { return (size_t)width * colors; }
};

// Decodes a lossless JPEG to `out`, which has `row_size()` numbers for each row.
inline bool decode_jpeg(const jpeg_t &jpeg, const uint8_t *from, size_t length, bool is_parallel, ushort *out) {
    bytes_t scan;
    if (!read_scan(from, length, is_parallel, scan)) return false;
    std::vector<std::unique_ptr<difference_table>> made(jpeg.colors);
    const size_t width = jpeg.row_size();
    const int colors = jpeg.colors;
    stream_t stream{scan, width, (size_t)jpeg.height, colors, {}};
    for (int c = 0; c < colors; c++) {
        const int same = (int)(std::find(jpeg.codes.begin(), jpeg.codes.end(), jpeg.codes[c]) - jpeg.codes.begin());
        if (same == c) made[c].reset(new difference_table(jpeg.codes[c], jpeg.kind));
        stream.tables.push_back(made[same].get());
    }
    std::vector<ushort> initial(colors, (ushort)(1 << (jpeg.bits - 1)));
    if (is_parallel && jpeg.predictor == 1) return decode_stream(stream, initial.data(), 1, out);

    reader_t reader(scan, 0);
    bool is_broken = false;
    for (int row = 0; row < jpeg.height && !is_broken && !reader.is_over; row++) {
        ushort *line = out + row * width;
        decode_row(stream, reader, line, is_broken);
        for (int c = 0; c < colors; c++) initial[c] = row ? line[c - (ptrdiff_t)width] : initial[c];
        if (row == 0 || jpeg.predictor == 1) {
            for (size_t x = 0; x < width; x++) line[x] += initial[x % colors];
            continue;
        }
        // `decode_row` has added up the differences, but these need each one.
        for (size_t x = width - 1; x >= (size_t)colors; x--) line[x] -= line[x - colors];
        for (int c = 0; c < colors; c++) line[c] += initial[c];
        for (size_t x = colors; x < width; x++) {
            const int left = line[x - colors], above = line[x - width], corner = line[x - width - colors];
            int guess = above;
            switch (jpeg.predictor) {
            case 3: guess = corner; break;
            case 4: guess = left + above - corner; break;
            case 5: guess = left + ((above - corner) >> 1); break;
            case 6: guess = above + ((left - corner) >> 1); break;
            case 7: guess = (left + above) >> 1; break;
            }
            line[x] += (ushort)guess;
        }
    }
    return !is_broken && !reader.is_past_end();
}

} // namespace fast

struct LibRaw::fast_decoders {
    LibRaw &raw;
    const libraw_image_sizes_t &sizes = raw.imgdata.sizes;
    const unpacker_data_t &data = raw.libraw_internal_data.unpacker_data;
    LibRaw_abstract_datastream *input = raw.libraw_internal_data.internal_data.input;
    ushort *out = raw.imgdata.rawdata.raw_image;
    const ushort *curve = raw.imgdata.color.curve;

    bool load();
    bool read(INT64 offset, fast::bytes_t &bytes);
    // Reads the start of a JPEG, and leaves the input at its data.
    bool start_jpeg(fast::jpeg_t &jpeg);
    bool nikon();
    bool pentax();
    bool samsung2();
    bool pairs(const fast::codes_t &codes);
    bool canon();
    bool tiles(bool is_sony);
    bool packed(size_t row_bytes, int unit, bool swaps_columns, const ushort *values);
    bool packed_dng();
    bool packed_rows();
    bool sony2();
    bool panasonic();
    bool olympus();
    bool samsung3();
};


// Reads the file from `offset` to its end.
bool LibRaw::fast_decoders::read(INT64 offset, fast::bytes_t &bytes) {
    const INT64 length = input->size() - offset;
    if (offset < 0 || length <= 0 || length > INT_MAX / 2 || !bytes.allocate((size_t)length)) return false;
    input->seek(offset, SEEK_SET);
    const int count = input->read(bytes.data.get(), 1, (size_t)length);
    if (count <= 0) return false;
    bytes.shorten(count);
    return true;
}

bool LibRaw::fast_decoders::start_jpeg(fast::jpeg_t &jpeg) {
    jhead head;
    const bool is_jpeg = raw.ljpeg_start(&head, 0);
    bool is_known = is_jpeg && head.algo == 0xc3 && !head.sraw && head.restart == INT_MAX && head.psv >= 1 && head.psv <= 7 && head.clrs <= 4;
    // Damaged files may have tables without any codes.
    for (int c = 0; is_known && c < head.clrs; c++) is_known = head.huff[c][0] > 0;
    if (is_known) {
        const bool is_old_dng = raw.imgdata.idata.dng_version && raw.imgdata.idata.dng_version < 0x1010000;
        jpeg = {head.wide, head.high, head.clrs, head.bits, head.psv, {}, is_old_dng ? fast::code_kind::OLD_DNG_JPEG : fast::code_kind::JPEG};
        for (int c = 0; c < head.clrs; c++) jpeg.codes.emplace_back(head.huff[c], head.huff[c] + 1 + (1 << head.huff[c][0]));
    }
    raw.ljpeg_end(&head);
    return is_known;
}

bool LibRaw::fast_decoders::nikon() {
    uchar version[2];
    input->seek(data.meta_offset, SEEK_SET);
    if (input->read(version, 1, 2) != 2) return false;
    if (version[0] == 0x49 || version[1] == 0x58) input->seek(2110, SEEK_CUR);
    ushort initial[4];
    raw.read_shorts(initial, 4);
    if (version[0] == 0x44 && (version[1] == 0x20 || version[1] == 0x40)) {
        // Some change their codes in the middle.
        input->seek(data.meta_offset + 562, SEEK_SET);
        if (raw.get2()) return false;
    }
    // How many codes have each length from 1 to 16, and then what they stand for.
    static const uchar trees[4][32] = {
        {0, 1, 5, 1, 1, 1, 1, 1, 1, 2, 0, 0, 0, 0, 0, 0, 5, 4, 3, 6, 2, 7, 1, 0, 8, 9, 11, 10, 12},        // 12 bits, lossy
        {0, 1, 4, 2, 3, 1, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 5, 4, 6, 3, 7, 2, 8, 1, 9, 0, 10, 11, 12},       // 12 bits, lossless
        {0, 1, 4, 3, 1, 1, 1, 1, 1, 2, 0, 0, 0, 0, 0, 0, 5, 6, 4, 7, 8, 3, 9, 2, 1, 0, 10, 11, 12, 13, 14}, // 14 bits, lossy
        {0, 1, 4, 2, 2, 3, 1, 2, 0, 0, 0, 0, 0, 0, 0, 0, 7, 6, 8, 5, 9, 4, 10, 3, 11, 12, 2, 0, 1, 13, 14}, // 14 bits, lossless
    };
    const uchar *tree = trees[(data.tiff_bps == 14 ? 2 : 0) + (version[0] == 0x46 ? 1 : 0)];

    fast::bytes_t bytes;
    if (!read(data.data_offset, bytes)) return false;
    ushort *made = raw.make_decoder(tree);
    const fast::codes_t codes(made, made + 1 + (1 << made[0]));
    raw.free(made);
    const fast::difference_table table(codes, fast::code_kind::NIKON);
    const size_t width = sizes.raw_width;
    const int height = sizes.height;
    if (!fast::decode_stream({bytes, width, (size_t)height, 2, {&table, &table}}, initial, 2, out)) return false;
#pragma omp parallel for
    for (int row = 0; row < height; row++) {
        ushort *line = out + row * width;
        for (size_t x = 0; x < width; x++) line[x] = curve[std::min(std::max<int>((short)line[x], 0), 0x3fff)];
    }
    return true;
}

// Pentax and older cameras of Samsung.
bool LibRaw::fast_decoders::pairs(const fast::codes_t &codes) {
    fast::bytes_t bytes;
    if (!read(data.data_offset, bytes)) return false;
    const fast::difference_table table(codes, fast::code_kind::JPEG);
    const ushort initial[4] = {0, 0, 0, 0};
    return fast::decode_stream({bytes, sizes.raw_width, sizes.raw_height, 2, {&table, &table}}, initial, 2, out);
}

bool LibRaw::fast_decoders::pentax() {
    input->seek(data.meta_offset, SEEK_SET);
    const int count = (raw.get2() + 12) & 15;
    input->seek(12, SEEK_CUR);
    if (count > 15) return false;
    ushort first[15];
    uchar length[15];
    for (int i = 0; i < count; i++) first[i] = raw.get2();
    if ((int)input->read(length, 1, count) != count) return false;
    fast::codes_t codes(4097);
    codes[0] = 12;
    for (int i = 0; i < count; i++) {
        if (length[i] > 12) return false;
        for (int at = first[i]; at <= ((first[i] + (4096 >> length[i]) - 1) & 4095); at++) codes[at + 1] = length[i] << 8 | i;
    }
    return pairs(codes);
}

bool LibRaw::fast_decoders::samsung2() {
    static const ushort lengths[14] = {0x304, 0x307, 0x206, 0x205, 0x403, 0x600, 0x709, 0x80a, 0x90b, 0xa0c, 0xa0d, 0x501, 0x408, 0x402};
    fast::codes_t codes{10};
    for (ushort entry : lengths) for (int i = 0; i < 1024 >> (entry >> 8); i++) codes.push_back(entry);
    return pairs(codes);
}

// The one JPEG of a CR2 file, which has the photo in upright slices.
bool LibRaw::fast_decoders::canon() {
    const size_t raw_width = sizes.raw_width, raw_height = sizes.raw_height;
    const ushort *slice = data.cr2_slice;
    if ((data.load_flags & 1) || raw_width == 3984 || (slice[0] && (!slice[1] || !slice[2]))) return false;
    fast::jpeg_t jpeg;
    if (!start_jpeg(jpeg)) return false;
    fast::bytes_t bytes;
    const size_t width = jpeg.row_size(), count = width * jpeg.height;
    if (count > raw_width * (raw_height + 1) || !read(input->tell(), bytes)) return false;
    fast::bytes_t decoded;
    if (!decoded.allocate(count * sizeof(ushort))) return false;
    ushort *pixels = (ushort *)decoded.data.get();
    if (!fast::decode_jpeg(jpeg, bytes.data.get(), bytes.size, true, pixels)) return false;

    const size_t first_width = slice[0] ? slice[1] : raw_width;
    const size_t slice_count = slice[0] ? slice[0] : 0;
    const size_t slice_size = first_width * raw_height;
#pragma omp parallel for
    for (int line = 0; line < jpeg.height; line++) {
        for (size_t at = line * width, end = at + width; at < end;) {
            const size_t index = std::min(at / slice_size, slice_count);
            const size_t own_width = slice[0] && index == slice_count ? slice[2] : first_width;
            const size_t inside = at - index * slice_size, x = inside % own_width;
            const size_t row = inside / own_width, column = index * first_width + x;
            const size_t run = std::min(own_width - x, end - at);
            if (row < raw_height) for (size_t i = 0; i < run && column + i < raw_width; i++) out[row * raw_width + column + i] = curve[pixels[at + i]];
            at += run;
        }
    }
    return true;
}

// DNG and Sony files with lossless JPEGs: one for each tile, or one for the whole photo.
bool LibRaw::fast_decoders::tiles(bool is_sony) {
    const size_t raw_width = sizes.raw_width, raw_height = sizes.raw_height;
    if (!is_sony && (!raw.imgdata.idata.filters || data.tiff_samples != 1)) return false;
    const bool is_tiled = data.tile_length < INT_MAX;
    const size_t tile_width = is_tiled ? data.tile_width : raw_width, tile_height = is_tiled ? data.tile_length : raw_height;
    if (!tile_width || !tile_height) return false;
    const size_t across = (raw_width + tile_width - 1) / tile_width, down = (raw_height + tile_height - 1) / tile_height;
    if (across * down > 65536) return false;

    struct tile_t {
        fast::jpeg_t jpeg;
        INT64 offset;
    };
    std::vector<tile_t> tiles(across * down);
    INT64 first = INT64_MAX;
    for (size_t i = 0; i < tiles.size(); i++) {
        if (is_tiled) {
            input->seek(data.data_offset + 4 * i, SEEK_SET);
            input->seek(raw.get4(), SEEK_SET);
        }
        if (!start_jpeg(tiles[i].jpeg)) return false;
        tiles[i].offset = input->tell();
        first = std::min(first, tiles[i].offset);
        const fast::jpeg_t &jpeg = tiles[i].jpeg;
        // LibRaw reads those in another way.
        if (is_sony ? jpeg.colors != 4 : jpeg.colors > 1 && jpeg.colors * jpeg.row_size() == raw_width) return false;
    }
    fast::bytes_t bytes;
    if (!read(first, bytes)) return false;

    const bool has_many = tiles.size() >= 4;
    bool is_broken = false;
#pragma omp parallel for schedule(dynamic) if (has_many) reduction(|| : is_broken)
    for (int i = 0; i < (int)tiles.size(); i++) {
        const fast::jpeg_t &jpeg = tiles[i].jpeg;
        const size_t width = jpeg.row_size(), skipped = tiles[i].offset - first;
        fast::bytes_t decoded;
        const bool has_room = skipped < bytes.size && decoded.allocate(width * jpeg.height * sizeof(ushort));
        ushort *pixels = (ushort *)decoded.data.get();
        if (!has_room || !fast::decode_jpeg(jpeg, bytes.data.get() + skipped, bytes.size - skipped, !has_many, pixels)) {
            is_broken = true;
            continue;
        }
        const size_t top = i / across * tile_height, left = i % across * tile_width;
        if (is_sony) {
            // Each pixel of the JPEG has a block of 2 by 2 sites.
            for (size_t y = 0; y < (size_t)jpeg.height && top + y * 2 + 1 < raw_height; y++) {
                const ushort *from = &pixels[y * width];
                ushort *upper = out + (top + y * 2) * raw_width + left, *lower = upper + raw_width;
                for (size_t x = 0; x < (size_t)jpeg.width && left + x * 2 + 1 < raw_width; x++) {
                    memcpy(upper + x * 2, from + x * 4, 4);
                    memcpy(lower + x * 2, from + x * 4 + 2, 4);
                }
            }
            continue;
        }
        const size_t row_width = std::min(tile_width, raw_width), rows = (width * jpeg.height + row_width - 1) / row_width;
#pragma omp parallel for if (!has_many)
        for (int y = 0; y < (int)std::min(rows, raw_height - top); y++) {
            const size_t from = y * row_width, count = std::min({row_width, raw_width - left, width * jpeg.height - from});
            for (size_t x = 0; x < count; x++) out[(top + y) * raw_width + left + x] = curve[pixels[from + x]];
        }
    }
    return !is_broken;
}

// Sites with a fixed number of bits. The bytes of each `unit` are in reverse.
bool LibRaw::fast_decoders::packed(size_t row_bytes, int unit, bool swaps_columns, const ushort *values) {
    const int bits = data.tiff_bps;
    const size_t width = sizes.raw_width, height = sizes.raw_height;
    // With an odd width, the last pair of columns would reach into the next row.
    if (bits < 8 || bits > 16 || row_bytes % unit || (swaps_columns && width % 2)) return false;
    fast::bytes_t bytes;
    if (!read(data.data_offset, bytes) || bytes.size < row_bytes * height) return false;
#pragma omp parallel
    {
        std::vector<uint8_t> line(row_bytes + 8);
#pragma omp for
        for (int row = 0; row < (int)height; row++) {
            const uint8_t *from = bytes.data.get() + row * row_bytes;
            for (size_t i = 0; i < row_bytes; i += unit) for (int j = 0; j < unit; j++) line[i + unit - 1 - j] = from[i + j];
            ushort *to = out + row * width;
            for (size_t x = 0, bit = 0; x < width; x++, bit += bits) {
                const uint8_t *at = &line[bit >> 3];
                const uint32_t near = (uint32_t)at[0] << 16 | at[1] << 8 | at[2];
                const uint32_t value = near >> (24 - bits - (bit & 7)) & ((1u << bits) - 1);
                to[x ^ swaps_columns] = values ? values[value] : (ushort)value;
            }
        }
    }
    return true;
}

bool LibRaw::fast_decoders::packed_dng() {
    if (data.tile_length < INT_MAX || data.tiff_samples != 1 || !raw.imgdata.idata.filters) return false;
    // Only those with 16 bits follow the order of the bytes in the file.
    const bool is_little = data.tiff_bps == 16 && data.order == 0x4949;
    return packed(((size_t)sizes.raw_width * data.tiff_bps + 7) / 8, is_little ? 2 : 1, false, curve);
}

bool LibRaw::fast_decoders::packed_rows() {
    // 24 is for the size of the unit, 64 for pairs of columns and 128 for even rows.
    if (data.load_flags & ~(24u | 64 | 128)) return false;
    size_t row_bytes = (size_t)sizes.raw_width * data.tiff_bps / 8;
    row_bytes += row_bytes & data.load_flags >> 7;
    if (row_bytes * 8 < (size_t)sizes.raw_width * data.tiff_bps) return false;
    return packed(row_bytes, 1 + (data.load_flags & 24) / 8, data.load_flags & 64, nullptr);
}

// Blocks of 16 bytes, with a highest and a lowest number, and 7 bits for each of 14 between them.
bool LibRaw::fast_decoders::sony2() {
    const size_t width = sizes.raw_width, height = sizes.height;
    if ((raw.imgdata.rawparams.specials & LIBRAW_RAWSPECIAL_SONYARW2_ALLFLAGS) || width % 32 || data.order != 0x4949) return false;
    fast::bytes_t bytes;
    if (!read(data.data_offset, bytes) || bytes.size < width * height) return false;
#pragma omp parallel for
    for (int row = 0; row < (int)height; row++) {
        const uint8_t *from = bytes.data.get() + row * width;
        for (size_t block = 0; block < width / 16; block++, from += 16) {
            const uint32_t head = fast::load_little(from);
            const int highest = head & 0x7ff, lowest = head >> 11 & 0x7ff;
            const int highest_at = head >> 22 & 15, lowest_at = head >> 26 & 15;
            int shift = 0;
            while (shift < 4 && 0x80 << shift <= highest - lowest) shift++;
            // Even and odd sites take turns, in blocks of 16 each.
            ushort *to = out + row * width + block / 2 * 32 + block % 2;
            for (int i = 0, bit = 30; i < 16; i++) {
                int value;
                if (i == highest_at) value = highest;
                else if (i == lowest_at) value = lowest;
                else {
                    value = std::min((((from[bit >> 3] | from[(bit >> 3) + 1] << 8) >> (bit & 7) & 0x7f) << shift) + lowest, 0x7ff);
                    bit += 7;
                }
                to[i * 2] = curve[value << 1];
            }
        }
    }
    return true;
}

// Groups of 14 sites in 16 bytes, which start with the last byte.
bool LibRaw::fast_decoders::panasonic() {
    constexpr size_t BLOCK = 0x4000;
    const size_t width = sizes.raw_width, height = sizes.raw_height, split = data.load_flags;
    if (data.pana_encoding == 5 || split >= BLOCK || width % 14) return false;
    fast::bytes_t bytes;
    const size_t groups = width / 14, blocks = (groups * height * 16 + BLOCK - 1) / BLOCK;
    if (!read(data.data_offset, bytes) || bytes.size < blocks * BLOCK) return false;
#pragma omp parallel for
    for (int row = 0; row < (int)height; row++) {
        ushort *to = out + row * width;
        for (size_t group = row * groups, end = group + groups; group < end; group++, to += 14) {
            // The end of each block comes first in the file.
            const size_t block = group * 16 / BLOCK * BLOCK, inside = group * 16 % BLOCK;
            uint8_t near[17];
            for (size_t i = 0; i < 16; i++) near[i] = bytes.data.get()[block + (inside + i + BLOCK - split) % BLOCK];
            near[16] = 0;
            int position = 128;
            auto take = [&](int count) {
                position -= count;
                return (near[position >> 3] | near[(position >> 3) + 1] << 8) >> (position & 7) & ((1 << count) - 1);
            };
            int guess[2] = {0, 0}, seen[2] = {0, 0}, shift = 0;
            for (int i = 0; i < 14; i++) {
                const int c = i & 1;
                if (i % 3 == 2) shift = 4 >> (3 - take(2));
                if (seen[c]) {
                    if (const int change = take(8)) {
                        if ((guess[c] -= 0x80 << shift) < 0 || shift == 4) guess[c] &= ~(~0u << shift);
                        guess[c] += change << shift;
                    }
                } else if ((seen[c] = take(8)) || i > 11) {
                    guess[c] = seen[c] << 4 | take(4);
                }
                to[i] = (ushort)guess[c];
            }
        }
    }
    return true;
}

// Olympus and OM System. The length of each code depends on the ones before, so one thread finds the
// codes. They say how far each site is from a guess, which two threads then work out.
bool LibRaw::fast_decoders::olympus() {
    const auto &tags = raw.imgdata.makernotes.olympus;
    const int low_bits = tags.tagX640, middle_bits = tags.tagX643, zeros_most = std::max<int>(1, tags.tagX652);
    const int start = tags.tagX642, carry_shift = tags.tagX644, small = 1 << (tags.tagX645 & 0x1f), length_most = tags.tagX651;
    if (low_bits < 0 || middle_bits < 0 || low_bits + middle_bits > 8 || zeros_most > 24 || carry_shift < 0 || carry_shift > 15 || length_most > 15) return false;
    const int header = tags.tagX653;
    if (header < 1 || header > 8 || tags.tagX641 > 16 || start << low_bits > 0xffff) return false;
    fast::bytes_t bytes;
    if (!read(data.data_offset, bytes)) return false;
    // A one after zeros, and then two empty bytes.
    for (int i = 0; i < header + 2; i++) if (bytes.data.get()[i] != (i == header - 1)) return false;

    // For how many bits the last code had, and whether those before it were small for a while.
    int lengths[2][17];
    for (int bits = 0; bits <= 16; bits++) {
        lengths[0][bits] = std::min<int>(tags.tagX649 + std::max<int>(bits - (int)tags.tagX650, -1) + 1, length_most);
        lengths[1][bits] = std::min<int>(tags.tagX647 + std::max<int>(bits - (int)tags.tagX648, -1) + 1, length_most);
    }
    const int first_length = std::min<int>(tags.tagX649, length_most), calm_count = tags.tagX646;
    const int head_bits = 1 + middle_bits + low_bits;
    const size_t width = sizes.raw_width, height = sizes.raw_height;

    // Everything goes on from the last site with the same color.
    struct last_t { int code, small_count, carry; };
    // Puts what to add to the guess in place of each site. Gives up on differences that don't fit.
    fast::reader_t reader(bytes, (header + 2) * 8);
    bool fits = true;
    auto find_change = [&](last_t &last, int length) __attribute__((always_inline)) {
        reader.fill();
        uint64_t window = reader.window;
        const int head = (int)(window >> (64 - head_bits));
        window <<= head_bits;
        int high = __builtin_clzll(window | 1);
        if (high < zeros_most) {
            last.code = high << length | (int)(window << high << 1 >> 1 >> (63 - length));
            reader.skip(head_bits + high + 1 + length);
        } else {
            reader.skip(head_bits + zeros_most);
            high = length == 15 ? 0 : reader.take(15 - length);
            reader.skip(1);
            reader.fill();
            last.code = high << length | (length ? reader.take(length) : 0);
        }
        const int sign = -(head >> (middle_bits + low_bits)), middle = head >> low_bits & ((1 << middle_bits) - 1);
        int change = last.code ^ sign, carried = 0;
        if (middle_bits) {
            const int shift = middle_bits == 1 ? 1 : 2;
            const int carry = last.carry;
            change = middle + (carry + change) * (1 << shift);
            carried = shift == 1 ? carry + (change >> 1) : ((change >> 1) & ~1) + carry + (change >> 2);
        }
        carried = carry_shift == 15 ? 0 : carried >> carry_shift;
        last.carry = (short)carried;
        const int all = change * (1 << low_bits) + (head & ((1 << low_bits) - 1));
        fits &= all == (short)all && carried == last.carry;
        return (ushort)all;
    };
    auto find_next = [&](last_t &last) __attribute__((always_inline)) {
        last.small_count = small >= last.code ? last.small_count + 1 : 0;
        const int code = last.code & 0xffff;
        return find_change(last, lengths[last.small_count >= calm_count][code ? 32 - __builtin_clz(code) : 0]);
    };
    for (size_t row = 0; row < height; row++) {
        ushort *line = out + row * width;
        last_t even = {}, odd = {};
        line[0] = find_change(even, first_length);
        if (width > 1) line[1] = find_change(odd, first_length);
        size_t x = 2;
        for (; x + 2 <= width; x += 2) {
            line[x] = find_next(even);
            line[x + 1] = find_next(odd);
        }
        if (x < width) line[x] = find_next(even);
        if (reader.is_over || !fits) return false;
    }
    if (reader.is_past_end()) return false;

    // Guesses need the site to the left and those two rows above, so even and odd rows are apart.
    const int near = 1 << tags.tagX641;
    // Without branches, since those would go either way half of the time.
    const auto guess = [near](int left, int up, int corner) {
        const int least = std::min(left, up), most = std::max(left, up);
        const int slope = up + left - corner, limited = std::min(std::max(slope, least), most);
        const int is_flat = (std::abs(up - corner) <= near) & (std::abs(left - corner) <= near) & (slope > least) & (slope < most);
        return limited + ((((up + left) >> 1) - limited) & -is_flat);
    };
    bool is_broken = false;
#pragma omp parallel for num_threads(2) reduction(|| : is_broken)
    for (int first = 0; first < 2; first++) {
        const std::vector<ushort> none(width, (ushort)(start << low_bits));
        for (size_t row = first; row < height && !is_broken; row += 2) {
            ushort *line = out + row * width;
            const ushort *above = row < 2 ? none.data() : line - 2 * width;
            int left_even = start, left_odd = start, corner_even = start, corner_odd = start;
            for (size_t x = 0; x < width; x += 2) {
                const int up_even = above[x] >> low_bits, site_even = (short)line[x] + guess(left_even, up_even, corner_even) * (1 << low_bits);
                left_even = site_even >> low_bits;
                corner_even = up_even;
                line[x] = (ushort)site_even;
                if (x + 1 == width) break;
                const int up_odd = above[x + 1] >> low_bits, site_odd = (short)line[x + 1] + guess(left_odd, up_odd, corner_odd) * (1 << low_bits);
                left_odd = site_odd >> low_bits;
                corner_odd = up_odd;
                line[x + 1] = (ushort)site_odd;
                // Damaged files may drift far away.
                if (std::max(std::abs(left_even), std::abs(left_odd)) > 1 << 20) {
                    is_broken = true;
                    break;
                }
            }
        }
    }
    return !is_broken;
}

// Samsung's newer cameras. Each row has blocks of 16 sites, which say how many bits their
// differences have, and starts at a multiple of 16 bytes.
struct samsung_row_t {
    unsigned options, depth;
    bool is_odd;
    int scale = 0, guess_kind = 7;
    unsigned lengths[3][2];

    samsung_row_t(unsigned options, unsigned depth, size_t row) : options(options), depth(depth), is_odd(row & 1) {
        for (auto &pair : lengths) pair[0] = pair[1] = row < 2 ? 7 : 4;
    }

    // Reads the start of the block at `x`: how many bits each four of its differences have.
    bool start_block(fast::reader_t &reader, size_t x, int counts[4]) {
        reader.fill();
        if (!(options & 4) && x % 64 == 0) {
            const int change = reader.take(2);
            if (change == 3) scale = reader.take(12);
            else scale += change == 1 ? -2 : change == 2 ? 2 : 0;
        }
        if (options & 2) guess_kind = reader.take(1) ? 3 : 7;
        else if (!reader.take(1)) guess_kind = reader.take(3);

        std::fill_n(counts, 4, 0);
        if (!(options & 1) && reader.take(1)) return true;
        int changes[4];
        for (int i = 0; i < 4; i++) changes[i] = reader.take(2);
        reader.fill();
        for (int i = 0; i < 4; i++) {
            unsigned *own = lengths[is_odd ? i >> 1 : ((i >> 1) + 2) % 3];
            counts[i] = changes[i] == 3 ? reader.take(4) : (int)own[0] + (changes[i] == 1) - (changes[i] == 2);
            own[0] = own[1];
            own[1] = counts[i];
            if (counts[i] < 0 || counts[i] > (int)depth + 1) return false;
        }
        return true;
    }
};

bool LibRaw::fast_decoders::samsung3() {
    const size_t width = sizes.raw_width, height = sizes.raw_height;
    fast::bytes_t bytes;
    if ((raw.imgdata.rawparams.options & LIBRAW_RAWOPTIONS_LEGACY_SAMSUNG3_DECODER) || width < 646 || height < 436 || width % 16) return false;
    if (!read(data.data_offset, bytes)) return false;
    // The bytes of each group of 4 are in reverse.
#pragma omp parallel for
    for (int i = 0; i < (int)(bytes.size / 4); i++) {
        uint8_t *four = bytes.data.get() + (size_t)i * 4;
        std::swap(four[0], four[3]);
        std::swap(four[1], four[2]);
    }
    fast::reader_t header(bytes, 20);
    const unsigned depth = header.take(4) + 1;
    fast::reader_t rest(bytes, 84);
    const unsigned options = rest.take(4);
    rest.skip(26);
    const ushort start = rest.take(14);
    const int highest = (1 << depth) - 1;

    // Skips over the differences to find where each row starts.
    std::vector<uint64_t> starts(height);
    fast::reader_t reader(bytes, 128);
    for (size_t row = 0; row < height; row++) {
        starts[row] = reader.bit();
        samsung_row_t state(options, depth, row);
        for (size_t x = 0; x < width; x += 16) {
            int counts[4];
            if (!state.start_block(reader, x, counts)) return false;
            reader.move_to(reader.bit() + 4 * (counts[0] + counts[1] + counts[2] + counts[3]));
        }
        if (reader.is_past_end()) return false;
        reader.move_to((reader.bit() + 127) / 128 * 128);
    }

    // Puts what to add to the guess in place of each site.
    const size_t blocks = width / 16;
    std::vector<uint8_t> guess_kinds(blocks * height);
    bool is_broken = false;
#pragma omp parallel for reduction(|| : is_broken)
    for (int row = 0; row < (int)height; row++) {
        fast::reader_t reader(bytes, starts[row]);
        samsung_row_t state(options, depth, row);
        ushort *line = out + row * width;
        for (size_t block = 0; block < blocks; block++, line += 16) {
            int counts[4];
            is_broken = !state.start_block(reader, block * 16, counts) || is_broken;
            guess_kinds[row * blocks + block] = (uint8_t)state.guess_kind;
            for (int i = 0; i < 16; i++) {
                if (i % 2 == 0) reader.fill();
                const int count = counts[i >> 2];
                // The first bit is the sign.
                const int bits = count ? (int32_t)((int64_t)reader.window >> (64 - count)) : 0;
                reader.skip(count);
                const int change = bits * (state.scale * 2 + 1) + state.scale;
                is_broken = is_broken || change != (short)change;
                line[(i & 7) * 2 + (state.is_odd ? 1 - (i >> 3) : i >> 3)] = (ushort)change;
            }
        }
    }
    if (is_broken) return false;

    // Guesses need the blocks before and the rows above, so this is one thread.
    for (size_t row = 0; row < height; row++) {
        ushort *line = out + row * width;
        for (size_t block = 0; block < blocks; block++, line += 16) {
            const int kind = guess_kinds[row * blocks + block];
            ushort guesses[16];
            if (kind == 7) {
                const ushort pair[2] = {block ? line[-2] : start, block ? line[-1] : start};
                for (int i = 0; i < 16; i++) guesses[i] = pair[i & 1];
            } else {
                static const int offsets[7] = {-4, -2, -2, 0, 0, 2, 4};
                const int shift = offsets[kind], mean = kind == 2 || kind == 4 ? 2 : 0;
                if (row < 2 || (row == 2 && block == 0 && shift < 0)) return false;
                // Greens are in the row above, one to the side, and the other colors two rows up.
                const ushort *near = line - width + shift, *far = line - 2 * width + shift;
                const ushort *even = row & 1 ? far : near + 1, *odd = row & 1 ? near : far + 1;
                for (int i = 0; i < 16; i += 2) {
                    guesses[i] = (even[i] + even[i + mean] + 1) >> 1;
                    guesses[i + 1] = (odd[i] + odd[i + mean] + 1) >> 1;
                }
            }
            for (int i = 0; i < 16; i++) line[i] = (ushort)std::min(std::max(guesses[i] + (short)line[i], 0), highest);
        }
    }
    return true;
}

// Decodes the file if this knows how, and otherwise leaves the input where LibRaw's decoder starts.
bool LibRaw::fast_decoders::load() {
    if (!out || raw.imgdata.image) return false;
    bool is_done = false;
    fast::prefer_large_pages(out, (size_t)sizes.raw_width * sizes.raw_height * sizeof *out);
    try {
        if (raw.load_raw == &LibRaw::nikon_load_raw) is_done = nikon();
        else if (raw.load_raw == &LibRaw::pentax_load_raw) is_done = pentax();
        else if (raw.load_raw == &LibRaw::samsung2_load_raw) is_done = samsung2();
        else if (raw.load_raw == &LibRaw::lossless_jpeg_load_raw) is_done = canon();
        else if (raw.load_raw == &LibRaw::lossless_dng_load_raw) is_done = tiles(false);
        else if (raw.load_raw == &LibRaw::sony_ljpeg_load_raw) is_done = tiles(true);
        else if (raw.load_raw == &LibRaw::packed_dng_load_raw) is_done = packed_dng();
        else if (raw.load_raw == &LibRaw::packed_load_raw) is_done = packed_rows();
        else if (raw.load_raw == &LibRaw::sony_arw2_load_raw) is_done = sony2();
        else if (raw.load_raw == &LibRaw::panasonic_load_raw) is_done = panasonic();
        else if (raw.load_raw == &LibRaw::olympus14_load_raw) is_done = olympus();
        else if (raw.load_raw == &LibRaw::samsung3_load_raw) is_done = samsung3();
    } catch (...) {
        // LibRaw's decoder finds the same problem, and says what it is.
    }
    if (!is_done) input->seek(data.data_offset, SEEK_SET);
    return is_done;
}
