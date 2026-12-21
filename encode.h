// Stream the five DH fields over multiple ticks. A column's runs are top first.
static uint8_t dto[MAX_PACKET];
static unsigned saved, part, field, cell, offset, previous, points, steps, modes;
static int64_t created;

static void begin_encoding(uint64_t pos, int64_t now) {
    created = now;
    saved = part = field = cell = 0;
    points = steps = modes = 1;
    end = overflow = 0;
    put(pos, 8);
    put(0, 4);
    saved = end;
    memcpy(dto, packet, end);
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

static int encode_batch(uint64_t pos) {
    unsigned from = saved;
    end = saved;
    overflow = 0;
    unsigned budget = 40000;
    while (part < 5) {
        if (!field && !cell) {
            offset = end;
            put(0, 4);
        }
        unsigned size = part ? 64 : 62 * 62;
        while (cell < size) {
            Column *c = &columns[cell_index(cell++)];
            if (!field)
                varint(c->n);
            else
                for (unsigned i = 0; i < c->n; i++) {
                    Run r = c->runs[i];
                    unsigned delta = r.bottom + r.height - previous;
                    if (field == 1)
                        varint((r.id << 2) | (r.light ? 2 : 0) | (delta != 0));
                    if (field == 2)
                        varint(r.height);
                    if (field == 3 && delta)
                        varint((delta << 1) ^ (0u - (delta >> 31)));
                    if (field == 4 && r.light)
                        put(r.light, 1);
                    previous = r.bottom;
                }
            if (overflow)
                return -1;
            unsigned cost = field ? c->n + 1 : 1;
            if (cost >= budget)
                goto pause;
            budget -= cost;
        }
        cell = previous = 0;
        if (++field == 5) {
            unsigned len = end - offset - 4;
            for (unsigned k = 0; k < 4; k++) {
                uint8_t b = len >> (24 - k * 8);
                if (offset + k < from)
                    dto[offset + k] = b;
                else
                    packet[offset + k] = b;
            }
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
        if (c->n + 1 >= budget)
            goto pause;
        budget -= c->n + 1;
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
    if (overflow || end > MAX_PACKET - 13)
        return -1;
    memcpy(dto + from, packet + from, end - from);
    saved = end;
    return 1;
pause:
    memcpy(dto + from, packet + from, end - from);
    saved = end;
    return 0;
}
