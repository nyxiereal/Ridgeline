// Stream the five DH fields over multiple ticks. A column's runs are top first.
static uint8_t dto[MAX_PACKET];
static unsigned saved, part, field, cell, offset, previous, points, steps, modes;
static int64_t created;

// Five terrain arrays, two 4096-byte metadata arrays, a palette and the fixed trailer.
#define DH_LZ4 1
#define DH_ZSTD_BLOCK 4

static int valid_section(const uint8_t *data, unsigned len) {
    if (len < 33 || data[len - 21] != 3)
        return 0;
    unsigned mode = data[len - 20];
    if (mode && mode != DH_LZ4 && mode != DH_ZSTD_BLOCK)
        return 0;
    unsigned at = 12;
    for (unsigned i = 0; i < 8; i++) {
        if (at > len || len - at < 4)
            return 0;
        unsigned n = read_be(data + at, 4);
        at += 4;
        if (!n || n > len - at)
            return 0;
        if (mode) {
            if (n < 9 || read_be(data + at, 4) != (mode == DH_LZ4 ? 0x04224d18 : 0x28b52ffd))
                return 0;
        } else if ((i == 5 || i == 6) && n != 4096)
            return 0;
        at += n;
    }
    return len - at == 21;
}

static void begin_encoding(uint64_t pos, int64_t now) {
    created = now;
    saved = part = field = cell = previous = 0;
    points = steps = modes = 1;
    packet = dto;
    output_limit = sizeof dto;
    end = overflow = 0;
    put(pos, 8);
    put(0, 4);
    saved = end;
}

static unsigned cell_index(unsigned i) {
    switch (part) {
    case 0:
        return (1 + i / 62) * 64 + 1 + i % 62;
    case 1:
        return i * 64;
    case 2:
        return i * 64 + 63;
    case 3:
        return 63 * 64 + i;
    default:
        return i;
    }
}

// Stops once `budget` runs and columns are written, and leaves what it did not use.
static int encode_batch(uint64_t pos, unsigned *budget) {
    packet = dto;
    output_limit = sizeof dto;
    end = saved;
    overflow = 0;
    while (part < 5) {
        if (!field && !cell) {
            offset = end;
            put(0, 4);
        }
        unsigned size = part ? 64 : 62 * 62;
        while (cell < size) {
            Column *c = &columns[cell_index(cell++)];
            // No field takes more than three bytes per run.
            if (output_limit - end < c->n * 3 + 3)
                return -1;
            uint8_t *out = dto + end;
            unsigned from = previous;
            Run *r = c->runs, *stop = r + c->n;
#define EMIT(value)                                                                                                    \
    do {                                                                                                               \
        unsigned v = value;                                                                                            \
        for (; v >= 128; v >>= 7)                                                                                      \
            *out++ = v | 128;                                                                                          \
        *out++ = v;                                                                                                    \
    } while (0)
            switch (field) {
            case 0:
                EMIT(c->n);
                break;
            case 1:
                for (; r < stop; from = r++->bottom)
                    EMIT((r->id << 2) | (r->light ? 2 : 0) | (unsigned)(r->bottom + r->height != (int)from));
                break;
            case 2:
                for (; r < stop; r++)
                    EMIT(r->height);
                break;
            case 3:
                for (; r < stop; from = r++->bottom) {
                    unsigned delta = r->bottom + r->height - from;
                    if (delta)
                        EMIT((delta << 1) ^ (0u - (delta >> 31)));
                }
                break;
            default:
                for (; r < stop; r++)
                    if (r->light)
                        *out++ = r->light;
            }
            if (field && c->n)
                previous = c->runs[c->n - 1].bottom;
            end = out - dto;
            unsigned cost = field ? c->n + 1 : 1;
            if (cost >= *budget)
                goto pause;
            *budget -= cost;
        }
        cell = previous = 0;
        if (++field == 5) {
            length_at(offset);
            saved = end;
            part++;
            field = 0;
        }
    }
    while (cell < 4096) {
        Column *c = &columns[cell++];
        unsigned hash = 1;
        for (unsigned i = 0; i < c->n; i++) {
            Run r = c->runs[i];
            unsigned high = r.height | (r.bottom << 12) | ((unsigned)r.light << 24);
            hash = hash * 31 + (r.id ^ high);
        }
        points = points * 31 + hash;
        steps = steps * 31 + 9;
        modes *= 31;
        if (c->n + 1 >= *budget)
            goto pause;
        *budget -= c->n + 1;
    }
    unsigned hash = (unsigned)pos ^ (pos >> 32);
    hash = ((hash * 31 + points) * 17 + steps) * 43 + modes;
    for (unsigned k = 0; k < 4; k++)
        dto[8 + k] = hash >> (24 - k * 8);
    put(4096, 4);
    for (int i = 0; i < 4096; i++)
        put(9, 1);
    put(4096, 4);
    for (int i = 0; i < 4096; i++)
        put(0, 1);
    offset = end;
    put(0, 4);
    put(count, 4);
    for (unsigned i = 0; i < count; i++)
        string(mapping[i].data, mapping[i].n);
    length_at(offset);
    put(3, 1);
    put(0, 1);
    put(1, 1);
    put(0, 1);
    put(0, 1);
    put(created, 8);
    put(created, 8);
    if (overflow)
        return -1;

    if (!valid_section(dto, end)) {
        // Reuse the sampled columns if a previous batch left an incomplete field.
        begin_encoding(pos, created);
        return 0;
    }
    saved = end;
    return 1;
pause:
    *budget = 0;
    saved = end;
    return 0;
}
