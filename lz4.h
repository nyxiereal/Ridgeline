// A small LZ4 frame writer. DH reads compression mode 1 as one frame per array.
#define LZ4_BLOCK 65536u

static unsigned load32(const uint8_t *p) {
    unsigned v;
    memcpy(&v, p, 4);
    return v;
}

static unsigned lz4_length(uint8_t *out, unsigned at, unsigned n) {
    for (; n >= 255; n -= 255)
        out[at++] = 255;
    out[at++] = n;
    return at;
}

// Returns the compressed size, or 0 when the block would not shrink below `cap`.
static unsigned lz4_block(const uint8_t *in, unsigned n, uint8_t *out, unsigned cap) {
    static uint16_t table[4096];
    memset(table, 0, sizeof table);
    unsigned at = 0, from = 0, i = 1;
    // The format reserves the last 5 bytes for literals and the last 12 for match starts.
    while (n > 12 && i < n - 12) {
        unsigned hash = load32(in + i) * 2654435761u >> 20, match = table[hash];
        table[hash] = i;
        if (match >= i || load32(in + match) != load32(in + i)) {
            // Speed up over data that does not repeat.
            i += 1 + ((i - from) >> 6);
            continue;
        }
        unsigned len = 4;
        while (i + len + 8 <= n - 5) {
            uint64_t a, b;
            memcpy(&a, in + i + len, 8);
            memcpy(&b, in + match + len, 8);
            if (a != b) {
                len += __builtin_ctzll(a ^ b) / 8;
                goto matched;
            }
            len += 8;
        }
        while (i + len < n - 5 && in[i + len] == in[match + len])
            len++;
    matched:;
        unsigned literals = i - from;
        if (at + literals + literals / 255 + len / 255 + 8 > cap)
            return 0;
        out[at++] = (literals < 15 ? literals : 15) << 4 | (len - 4 < 15 ? len - 4 : 15);
        if (literals >= 15)
            at = lz4_length(out, at, literals - 15);
        memcpy(out + at, in + from, literals);
        at += literals;
        out[at++] = i - match;
        out[at++] = (i - match) >> 8;
        if (len >= 19)
            at = lz4_length(out, at, len - 19);
        from = i += len;
    }
    unsigned literals = n - from;
    if (at + literals + literals / 255 + 3 > cap)
        return 0;
    out[at++] = (literals < 15 ? literals : 15) << 4;
    if (literals >= 15)
        at = lz4_length(out, at, literals - 15);
    memcpy(out + at, in + from, literals);
    return at + literals;
}

static unsigned le32(uint8_t *out, unsigned at, unsigned v) {
    memcpy(out + at, &v, 4);
    return at + 4;
}

// Version 1, independent 64 KiB blocks, no checksums. The last byte is the header checksum.
static const uint8_t lz4_header[] = {0x04, 0x22, 0x4d, 0x18, 0x60, 0x40, 0x82};

// Compress the encoded section over several ticks. `dto` keeps the raw arrays until the end.
static uint8_t packed[MAX_PACKET];
static unsigned pack_part, pack_from, pack_left, pack_at, pack_size;

static void begin_packing(void) {
    pack_part = pack_left = 0;
    pack_from = pack_at = 12;
    memcpy(packed, dto, 12);
}

static int pack_batch(unsigned budget) {
    while (pack_part < 8) {
        if (!pack_left) {
            pack_left = read_be(dto + pack_from, 4);
            pack_from += 4;
            pack_size = pack_at;
            pack_at += 4;
            if (pack_at + sizeof lz4_header + 64 > sizeof packed)
                return 1;
            memcpy(packed + pack_at, lz4_header, sizeof lz4_header);
            pack_at += sizeof lz4_header;
        }
        while (pack_left) {
            unsigned n = pack_left < LZ4_BLOCK ? pack_left : LZ4_BLOCK;
            if (pack_at + n + 64 > sizeof packed)
                return 1; // Keep the raw section.
            unsigned size = lz4_block(dto + pack_from, n, packed + pack_at + 4, n);
            if (size)
                le32(packed, pack_at, size);
            else {
                le32(packed, pack_at, n | 0x80000000u);
                memcpy(packed + pack_at + 4, dto + pack_from, n);
                size = n;
            }
            pack_at += 4 + size;
            pack_from += n;
            pack_left -= n;
            if (!pack_left)
                break;
            if (n >= budget)
                return 0;
            budget -= n;
        }
        pack_at = le32(packed, pack_at, 0);
        unsigned size = pack_at - pack_size - 4;
        for (unsigned k = 0; k < 4; k++)
            packed[pack_size + k] = size >> (24 - 8 * k);
        pack_part++;
    }
    if (pack_at + 21 < saved) {
        memcpy(packed + pack_at, dto + pack_from, 21);
        packed[pack_at + 1] = DH_LZ4;
        saved = pack_at + 21;
        memcpy(dto, packed, saved);
    }
    return 1;
}
