// Run one process per region. Only the terrain reader and wire encoder are linked.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>
#include <zstd.h>
#include "ridgeline.c"
#ifdef ARAGONITE
#include "tools/reader.h"
#endif

typedef struct {
    uint8_t *data;
    size_t size;
} Nbt;

static int ends_with(const char *s, const char *end) {
    size_t n = strlen(s), m = strlen(end);
    return n >= m && !strcmp(s + n - m, end);
}

static void copy_nbt(Nbt *to, const uint8_t *data, size_t n) {
    to->data = malloc(n);
    if (!to->data) {
        perror("malloc");
        exit(1);
    }
    memcpy(to->data, data, n);
    to->size = n;
}

#ifdef ARAGONITE
static void take_chunk(void *chunks, int i, const uint8_t *nbt, size_t n) { copy_nbt((Nbt *)chunks + i, nbt, n); }
#endif

// The only code that knows the region formats. Fills out[z * 32 + x] with the chunks marked in
// `wanted`, or all 1,024 if it is NULL. Missing or damaged chunks stay empty. Free with free_region.
static int read_region(const char *path, const uint8_t *wanted, Nbt out[1024]) {
    static uint8_t raw[sizeof snapshot], packed[256 * 4096];
    uint8_t locations[4096], header[5];
    memset(out, 0, 1024 * sizeof *out);
    if (ends_with(path, ".arag")) {
#ifdef ARAGONITE
        return !ag_read_chunks(path, wanted, take_chunk, out);
#else
        fprintf(stderr, "%s: build the baker with ARAGONITE=<its source folder> to read this\n", path);
        exit(2);
#endif
    }
    FILE *file = fopen(path, "rb");
    if (!file)
        return 0;
    int ok = fread(locations, 1, sizeof locations, file) == sizeof locations;
    for (unsigned i = 0; ok && i < 1024; i++) {
        unsigned sector = read_be(locations + 4 * i, 3);
        if ((wanted && !wanted[i]) || sector < 2 || fseek(file, (long)sector * 4096, SEEK_SET) ||
            fread(header, 1, 5, file) != 5 || header[4] < 1 || header[4] > 3)
            continue;
        unsigned size = read_be(header, 4) - 1;
        if (size > sizeof packed || fread(packed, 1, size, file) != size)
            continue;
        size_t n = size;
        const uint8_t *nbt = packed;
        if (header[4] != 3) {
            // Types 1 and 2 are gzip and zlib. Adding 32 to the window size detects either header.
            z_stream z = {.next_in = packed, .avail_in = size, .next_out = raw, .avail_out = sizeof raw};
            if (inflateInit2(&z, 15 + 32) != Z_OK)
                continue;
            int done = inflate(&z, Z_FINISH) == Z_STREAM_END;
            n = z.total_out;
            inflateEnd(&z);
            if (!done)
                continue;
            nbt = raw;
        }
        copy_nbt(&out[i], nbt, n);
    }
    fclose(file);
    return ok;
}

static void free_region(Nbt chunks[1024]) {
    for (unsigned i = 0; i < 1024; i++)
        free(chunks[i].data);
}

static int load_column_chunk(Nbt nbt, int cx, int cz, unsigned index) {
    if (!nbt.data || nbt.size >= sizeof snapshot)
        return 0;
    memcpy(snapshot, nbt.data, nbt.size);
    if (!prepare(nbt.size, 1))
        return 0;
    Text x = tags[FIELD(1, "xPos")].value, z = tags[FIELD(1, "zPos")].value;
    if (!IS(tags[FIELD(1, "status")].value, "minecraft:full") || x.n != 4 || z.n != 4 ||
        (int32_t)read_be(x.p, 4) != cx || (int32_t)read_be(z.p, 4) != cz)
        return 0;
    collect_beacons(cx, cz);
    if (beams.n)
        return 0;
    while (layer >= 0)
        if (!slice(index))
            return 0;
    return 1;
}

// DH expects one independent Zstandard frame per array, each with a known content size.
static void compress_section(int level) {
    static uint8_t packed[FILE_LIMIT];
    unsigned at = 12, out = 12;
    memcpy(packed, dto, at);
    for (unsigned i = 0; i < 8; i++) {
        unsigned n = read_be(dto + at, 4);
        at += 4;
        if (out + 4 + 21 >= sizeof packed)
            return;
        size_t size = ZSTD_compress(packed + out + 4, sizeof packed - out - 4 - 21, dto + at, n, level);
        if (ZSTD_isError(size))
            return;
        for (unsigned j = 0; j < 4; j++)
            packed[out + j] = size >> (24 - 8 * j);
        out += 4 + size;
        at += n;
    }
    if (out >= at)
        return;
    memcpy(packed + out, dto + at, 21);
    packed[out + 1] = DH_ZSTD_BLOCK;
    saved = out + 21;
    memcpy(dto, packed, saved);
}

// The columns of one section for Voxy clients: the position, the time, then 16 lengths and frames.
static uint8_t frames[FILE_LIMIT];
static unsigned frames_n;

static void begin_columns(uint64_t pos, uint64_t time) {
    for (unsigned k = 0; k < 8; k++) {
        frames[k] = pos >> (56 - 8 * k);
        frames[8 + k] = time >> (56 - 8 * k);
    }
    frames_n = 16;
}

static int add_column(int level) {
    unsigned n = encode_column(0);
    if (!n || frames_n + 4 >= sizeof frames)
        return 0;
    size_t size = ZSTD_compress(frames + frames_n + 4, sizeof frames - frames_n - 4, column_body, n, level);
    if (ZSTD_isError(size))
        return 0;
    for (unsigned j = 0; j < 4; j++)
        frames[frames_n + j] = size >> (24 - 8 * j);
    frames_n += 4 + size;
    return 1;
}

static void write_file(const char *dir, const char *part, uint64_t pos, const uint8_t *data, size_t n) {
    char path[1024];
    if (snprintf(path, sizeof path, "%s%s/%016llx", dir, part, (unsigned long long)pos) >= (int)sizeof path)
        exit(2);
    FILE *out = fopen(path, "wbx");
    if (!out || fwrite(data, 1, n, out) != n || fclose(out)) {
        perror(path);
        exit(1);
    }
}

// Writes `dir`/<position>, and `dir`/voxy/<position> if that directory exists.
static int bake(const char *region, int sx, int sz, const char *dir, int level) {
    static Nbt chunks[1024];
    uint8_t wanted[1024] = {0};
    uint64_t pos = 6 | ((uint64_t)(sx & 0x0fffffff) << 8) | ((uint64_t)(sz & 0x0fffffff) << 36);
    int64_t now = (int64_t)time(NULL) * 1000;
    char voxy[1024];
    int ok = snprintf(voxy, sizeof voxy, "%s/voxy", dir) < (int)sizeof voxy, both = ok && !access(voxy, W_OK);
#define REGION_INDEX(k) ((((sz * 4 + (k) % 4) & 31) * 32) + ((sx * 4 + (k) / 4) & 31))
    for (int k = 0; k < 16; k++)
        wanted[REGION_INDEX(k)] = 1;
    if (!read_region(region, wanted, chunks))
        ok = 0;
    count = beams.n = 0;
    memset(slots, 0, sizeof slots);
    for (unsigned k = 0; k < 4096; k++)
        columns[k].n = 0;
    begin_columns(pos, now);
    for (int k = 0; ok && k < 16; k++)
        ok = load_column_chunk(chunks[REGION_INDEX(k)], sx * 4 + k / 4, sz * 4 + k % 4, k) &&
             (!both || add_column(level));
    free_region(chunks);
    if (!ok)
        return 0;
    begin_encoding(pos, now);
    unsigned budget = 100000000;
    if (encode_batch(pos, &budget) != 1)
        return 0;
    compress_section(level);
    if (saved > FILE_LIMIT)
        return 0;
    write_file(dir, "", pos, dto, saved);
    if (both)
        write_file(dir, "/voxy", pos, frames, frames_n);
    return 1;
}

int main(int argc, char **argv) {
    if (argc != 3 && argc != 5)
        return 2;
    const char *name = strrchr(argv[2], '/');
    int rx, rz, used = 0;
    name = name ? name + 1 : argv[2];
    if (sscanf(name, "r.%d.%d%n", &rx, &rz, &used) != 2 || (strcmp(name + used, ".mca") && strcmp(name + used, ".arag")) ||
        rx < -58594 || rz < -58594 || rx > 58594 || rz > 58594)
        return 2;
    if (access(argv[2], R_OK)) {
        perror(argv[2]);
        return 1;
    }
    if (argc == 5) {
        int x = atoi(argv[3]), z = atoi(argv[4]);
        if (x >> 3 != rx || z >> 3 != rz)
            return 2;
        return bake(argv[2], x, z, argv[1], 12) ? 0 : 1;
    }
    int total = 0;
    for (int x = 0; x < 8; x++)
        for (int z = 0; z < 8; z++)
            total += bake(argv[2], rx * 8 + x, rz * 8 + z, argv[1], 17);
    printf("%d %s\n", total, name);
}
