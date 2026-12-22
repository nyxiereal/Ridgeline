// Run one process per Anvil region. Only the terrain reader and wire encoder are linked.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <zlib.h>
#include <zstd.h>
#include "ridgeline.c"

static int load_column_chunk(FILE *file, unsigned sector, int cx, int cz, unsigned index) {
    static uint8_t compressed[256 * 4096];
    uint8_t header[5];
    if (sector < 2 || fseek(file, (long)sector * 4096, SEEK_SET) ||
        fread(header, 1, 5, file) != 5 || header[4] != 2)
        return 0;
    unsigned size = read_be(header, 4) - 1;
    uLongf n = sizeof snapshot;
    if (size > sizeof compressed || fread(compressed, 1, size, file) != size ||
        uncompress(snapshot, &n, compressed, size) != Z_OK || !prepare(n, 1))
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

static int bake(FILE *file, const uint8_t *locations, int sx, int sz, const char *dir, int level) {
    count = beams.n = 0;
    memset(slots, 0, sizeof slots);
    for (unsigned k = 0; k < 4096; k++)
        columns[k].n = 0;
    for (int k = 0; k < 16; k++) {
        int x = sx * 4 + k / 4, z = sz * 4 + k % 4;
        unsigned i = (z & 31) * 32 + (x & 31);
        if (!load_column_chunk(file, read_be(locations + 4 * i, 3), x, z, k))
            return 0;
    }
    uint64_t pos = 6 | ((uint64_t)(sx & 0x0fffffff) << 8) | ((uint64_t)(sz & 0x0fffffff) << 36);
    begin_encoding(pos, (int64_t)time(NULL) * 1000);
    unsigned budget = 100000000;
    if (encode_batch(pos, &budget) != 1)
        return 0;
    compress_section(level);
    if (saved > FILE_LIMIT)
        return 0;
    char path[1024];
    if (snprintf(path, sizeof path, "%s/%016llx", dir, (unsigned long long)pos) >= (int)sizeof path)
        exit(2);
    FILE *out = fopen(path, "wbx");
    if (!out || fwrite(dto, 1, saved, out) != saved || fclose(out)) {
        perror(path);
        exit(1);
    }
    return 1;
}

int main(int argc, char **argv) {
    if (argc != 3 && argc != 5)
        return 2;
    const char *name = strrchr(argv[2], '/');
    int rx, rz, used = 0;
    name = name ? name + 1 : argv[2];
    if (sscanf(name, "r.%d.%d.mca%n", &rx, &rz, &used) != 2 || !used || name[used] ||
        rx < -58594 || rz < -58594 || rx > 58594 || rz > 58594)
        return 2;
    FILE *file = fopen(argv[2], "rb");
    uint8_t locations[4096];
    if (!file || fread(locations, 1, sizeof locations, file) != sizeof locations)
        return 1;
    if (argc == 5) {
        int x = atoi(argv[3]), z = atoi(argv[4]);
        if (x >> 3 != rx || z >> 3 != rz)
            return 2;
        return bake(file, locations, x, z, argv[1], 12) ? 0 : 1;
    }
    int total = 0;
    for (int x = 0; x < 8; x++)
        for (int z = 0; z < 8; z++)
            total += bake(file, locations, rx * 8 + x, rz * 8 + z, argv[1], 17);
    fclose(file);
    printf("%d %s\n", total, name);
}
