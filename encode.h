// Stream the five DH fields over multiple ticks. A column's runs are top first.
static uint8_t dto[MAX_PACKET];
static unsigned saved, part, field, cell, offset, previous, points, steps, modes;
static int64_t created;

// Five terrain arrays, two 4096-byte metadata arrays, a palette and the fixed trailer.
#define DH_ZSTD_BLOCK 4

static int valid_section(const uint8_t *data, unsigned len) {
    if (len < 33 || data[len - 21] != 3)
        return 0;
    unsigned mode = data[len - 20];
    if (mode && mode != DH_ZSTD_BLOCK)
        return 0;
    unsigned at = 12;
    for (unsigned i = 0; i < 8; i++) {
        if (at > len || len - at < 4)
            return 0;
        unsigned n = read_be(data + at, 4);
        at += 4;
        if (!n || n > len - at)
            return 0;
        if (mode == DH_ZSTD_BLOCK) {
            if (n < 9 || read_be(data + at, 4) != 0x28b52ffd)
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

static uint8_t *small(uint8_t *out, unsigned n) {
    while (n >= 128) {
        *out++ = n | 128;
        n >>= 7;
    }
    *out++ = n;
    return out;
}

// One value for each of the 4096 columns.
static void metadata(uint8_t value) {
    put(4096, 4);
    if (output_limit - end < 4096) {
        overflow = 1;
        return;
    }
    memset(dto + end, value, 4096);
    end += 4096;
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

// Takes what it encodes off the budget.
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
            // Every value here fits in three bytes.
            if (output_limit - end < 3 * (c->n + 1))
                return -1;
            uint8_t *out = dto + end;
            const Run *run = c->runs, *last = run + c->n;
            if (!field)
                out = small(out, c->n);
            else if (field == 1)
                for (; run < last; run++) {
                    out = small(out, (run->id << 2) | (run->light ? 2 : 0) |
                                         (run->bottom + run->height != previous));
                    previous = run->bottom;
                }
            else if (field == 2)
                for (; run < last; run++)
                    out = small(out, run->height);
            else if (field == 3)
                for (; run < last; run++) {
                    int delta = run->bottom + run->height - (int)previous;
                    if (delta)
                        out = small(out, ((unsigned)delta << 1) ^ (delta >> 31));
                    previous = run->bottom;
                }
            else
                for (; run < last; run++) {
                    *out = run->light;
                    out += run->light != 0;
                }
            end = out - dto;
            unsigned cost = c->n + 4;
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
        if (c->n + 4 >= *budget)
            goto pause;
        *budget -= c->n + 4;
    }
    unsigned hash = (unsigned)pos ^ (pos >> 32);
    hash = ((hash * 31 + points) * 17 + steps) * 43 + modes;
    for (unsigned k = 0; k < 4; k++)
        dto[8 + k] = hash >> (24 - k * 8);
    metadata(9);
    metadata(0);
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
