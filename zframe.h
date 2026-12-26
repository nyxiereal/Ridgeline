// A small Zstandard encoder for Voxy columns. LSS counts the bytes of each message, so a client on a
// slow line gets terrain sooner when columns are compressed. Blocks use raw literals and the
// predefined tables of RFC 8878, which any decoder reads.
typedef struct {
    uint16_t next[64];
    struct {
        int find;
        unsigned bits;
    } symbol[53];
    unsigned log;
} Fse;
static Fse length_table, offset_table, match_table;

static const int8_t length_counts[] = {4, 3, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 1, 1, 1, 2, 2,
                                       2, 2, 2, 2, 2, 2, 2, 3, 2, 1, 1, 1, 1, 1, -1, -1, -1, -1};
static const int8_t offset_counts[] = {1, 1, 1, 1, 1, 1, 2, 2, 2, 1, 1, 1, 1, 1, 1,
                                       1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1};
static const int8_t match_counts[] = {1, 4, 3, 2, 2, 2, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                                      1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                                      1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1, -1, -1};

static unsigned top_bit(unsigned v) { return 31 - __builtin_clz(v); }

static void fse_build(Fse *t, const int8_t *counts, unsigned n, unsigned log) {
    unsigned size = 1u << log, high = size - 1, at = 0, first[54] = {0};
    uint8_t cells[64];
    t->log = log;
    for (unsigned s = 0; s < n; s++) {
        first[s + 1] = first[s] + (counts[s] < 0 ? 1 : counts[s]);
        if (counts[s] < 0)
            cells[high--] = s;
    }
    for (unsigned s = 0; s < n; s++)
        for (int i = 0; i < counts[s]; i++) {
            cells[at] = s;
            do
                at = (at + size / 2 + size / 8 + 3) % size;
            while (at > high);
        }
    for (unsigned s = 0; s < n; s++) {
        unsigned count = counts[s] < 0 ? 1 : counts[s];
        unsigned most = count == 1 ? log : log - top_bit(count - 1);
        t->symbol[s].bits = (most << 16) - (count << most);
        t->symbol[s].find = (int)first[s] - (int)count;
    }
    for (unsigned i = 0; i < size; i++)
        t->next[first[cells[i]]++] = size + i;
}

// Bits are written from the last sequence to the first, because decoders read them backwards.
typedef struct {
    uint8_t *p, *stop;
    uint64_t held;
    unsigned n;
} Bits;

static void add_bits(Bits *b, unsigned value, unsigned n) {
    b->held |= (uint64_t)(value & ((1u << n) - 1)) << b->n;
    b->n += n;
}

static int flush_bits(Bits *b) {
    if (b->stop - b->p < 8)
        return 0;
    memcpy(b->p, &b->held, 8);
    b->p += b->n / 8;
    b->held >>= b->n / 8 * 8;
    b->n %= 8;
    return 1;
}

static unsigned fse_start(const Fse *t, unsigned s) {
    unsigned bits = t->symbol[s].bits, n = (bits + 32768) >> 16;
    return t->next[(((n << 16) - bits) >> n) + t->symbol[s].find];
}

static unsigned fse_step(Bits *b, const Fse *t, unsigned state, unsigned s) {
    unsigned n = (state + t->symbol[s].bits) >> 16;
    add_bits(b, state, n);
    return t->next[(state >> n) + t->symbol[s].find];
}

typedef struct {
    unsigned literals, match, offset; // The offset is a zstd offset value: 1 repeats the last one.
} Sequence;
static Sequence sequences[16384];

// Codes above 15 literals or 34 match bytes stand for a range, with the rest in extra bits.
static unsigned length_code(unsigned v, unsigned *base, unsigned *extra) {
    static const uint16_t bases[] = {16, 18, 20, 22, 24, 28, 32, 40, 48, 64};
    static const uint8_t bits[] = {1, 1, 1, 1, 2, 2, 3, 3, 4, 6};
    if (v < 16) {
        *base = v;
        *extra = 0;
        return v;
    }
    if (v >= 128) {
        *extra = top_bit(v);
        *base = 1u << *extra;
        return 19 + *extra;
    }
    unsigned k = 9;
    while (bases[k] > v)
        k--;
    *base = bases[k];
    *extra = bits[k];
    return 16 + k;
}

static unsigned match_code(unsigned v, unsigned *base, unsigned *extra) {
    static const uint16_t bases[] = {35, 37, 39, 41, 43, 47, 51, 59, 67, 83, 99};
    static const uint8_t bits[] = {1, 1, 1, 1, 2, 2, 3, 3, 4, 4, 5};
    if (v < 35) {
        *base = v;
        *extra = 0;
        return v - 3;
    }
    if (v >= 131) {
        *extra = top_bit(v - 3);
        *base = (1u << *extra) + 3;
        return 36 + *extra;
    }
    unsigned k = 10;
    while (bases[k] > v)
        k--;
    *base = bases[k];
    *extra = bits[k];
    return 32 + k;
}

static unsigned write_sequences(uint8_t *out, unsigned cap, unsigned n) {
    if (cap < 16)
        return 0;
    unsigned at = 0;
    if (n < 128)
        out[at++] = n;
    else {
        out[at++] = (n >> 8) + 128;
        out[at++] = n;
    }
    if (!n)
        return at;
    out[at++] = 0; // All three tables are the predefined ones.
    Bits b = {out + at, out + cap, 0, 0};
    unsigned lengths = 0, offsets = 0, matches = 0;
    for (unsigned i = n; i-- > 0;) {
        Sequence s = sequences[i];
        unsigned length_base, length_extra, match_base, match_extra;
        unsigned l = length_code(s.literals, &length_base, &length_extra);
        unsigned m = match_code(s.match, &match_base, &match_extra), o = top_bit(s.offset);
        if (i == n - 1) {
            matches = fse_start(&match_table, m);
            offsets = fse_start(&offset_table, o);
            lengths = fse_start(&length_table, l);
        } else {
            offsets = fse_step(&b, &offset_table, offsets, o);
            matches = fse_step(&b, &match_table, matches, m);
            lengths = fse_step(&b, &length_table, lengths, l);
        }
        if (!flush_bits(&b))
            return 0;
        add_bits(&b, s.literals - length_base, length_extra);
        add_bits(&b, s.match - match_base, match_extra);
        if (!flush_bits(&b))
            return 0;
        add_bits(&b, s.offset, o);
        if (!flush_bits(&b))
            return 0;
    }
    add_bits(&b, matches, match_table.log);
    add_bits(&b, offsets, offset_table.log);
    add_bits(&b, lengths, length_table.log);
    add_bits(&b, 1, 1);
    if (!flush_bits(&b))
        return 0;
    return b.p + (b.n != 0) - out;
}

static void le(uint8_t *out, unsigned v, unsigned n) {
    for (unsigned k = 0; k < n; k++)
        out[k] = v >> (8 * k);
}

// Writes one frame that states its content size. Returns 0 if the result would not be smaller.
static unsigned zstd_frame(const uint8_t *in, unsigned n, uint8_t *out, unsigned cap) {
    static uint32_t heads[8192];
    if (!length_table.log) {
        fse_build(&offset_table, offset_counts, sizeof offset_counts, 5);
        fse_build(&match_table, match_counts, sizeof match_counts, 6);
        fse_build(&length_table, length_counts, sizeof length_counts, 6);
    }
    if (cap > n)
        cap = n;
    if (cap < 64)
        return 0;
    memset(heads, 0, sizeof heads);
    le(out, 0xfd2fb528, 4);
    out[4] = 2 << 6 | 1 << 5; // One segment, with a content size of four bytes.
    le(out + 5, n, 4);
    unsigned at = 9, repeat = 1;
    for (unsigned from = 0; from < n;) {
        unsigned stop = n - from > 131072 ? from + 131072 : n, start = at + 3, literals = 0, count = 0;
        unsigned text = start + 3; // The literals follow a three-byte header.
        unsigned p = from, anchor = from;
        while (p + 12 < stop && count < 16384) {
            uint64_t v = load(in + p);
            unsigned slot = (v << 16) * 0x9e3779b97f4a7c15u >> 51, found = heads[slot];
            heads[slot] = p + 1;
            unsigned offset = p + 1 - found;
            if (!found || (load(in + found - 1) ^ v) << 16) {
                // Step faster through data that doesn't repeat.
                p += 1 + ((p - anchor) >> 6);
                continue;
            }
            unsigned q = p + 6, back = q - offset;
            while (q + 8 <= stop && load(in + q) == load(in + back))
                q += 8, back += 8;
            while (q < stop && in[q] == in[back])
                q++, back++;
            while (p > anchor && p > offset && in[p - 1] == in[p - 1 - offset])
                p--;
            unsigned run = p - anchor;
            if (text + literals + run + 8 > cap)
                return 0;
            memcpy(out + text + literals, in + anchor, run);
            literals += run;
            sequences[count++] = (Sequence){run, q - p, offset == repeat && run ? 1 : offset + 3};
            repeat = offset;
            // Packed data often repeats at the end of a match.
            if (q + 8 < stop)
                heads[(load(in + q - 2) << 16) * 0x9e3779b97f4a7c15u >> 51] = q - 1;
            p = anchor = q;
        }
        unsigned run = stop - anchor;
        if (text + literals + run + 8 > cap)
            return 0;
        memcpy(out + text + literals, in + anchor, run);
        literals += run;
        le(out + start, literals << 4 | 3 << 2, 3);
        unsigned size = write_sequences(out + text + literals, cap - text - literals, count);
        if (!size)
            return 0;
        size += 3 + literals;
        if (size > 131072)
            return 0;
        le(out + at, size << 3 | 2 << 1 | (stop == n), 3);
        at = start + size;
        from = stop;
    }
    return at;
}
