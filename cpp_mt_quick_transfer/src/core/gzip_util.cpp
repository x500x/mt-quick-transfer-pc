#include "core/gzip_util.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace mtqt {

// ---------------------------------------------------------------------------
// CRC32 (IEEE 802.3)
// ---------------------------------------------------------------------------

uint32_t crc32_ieee(const uint8_t* data, size_t len) {
    static uint32_t table[256];
    static bool inited = false;
    if (!inited) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        inited = true;
    }
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc = table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

// ---------------------------------------------------------------------------
// RFC 1951 DEFLATE (Fixed Huffman + LZ77 hash chain) -> RFC 1952 GZIP
// ---------------------------------------------------------------------------

namespace {

struct BitWriter {
    std::vector<uint8_t>& out;
    uint32_t bits = 0;
    int      nbits = 0;

    void put(uint32_t val, int count) {
        bits |= (val << nbits);
        nbits += count;
        while (nbits >= 8) {
            out.push_back((uint8_t)(bits & 0xFF));
            bits >>= 8;
            nbits -= 8;
        }
    }
    void put_rev(uint32_t val, int count) {
        uint32_t r = 0;
        for (int i = 0; i < count; ++i) {
            r = (r << 1) | ((val >> i) & 1u);
        }
        put(r, count);
    }
    void flush() {
        if (nbits > 0) {
            out.push_back((uint8_t)(bits & 0xFF));
            bits = 0;
            nbits = 0;
        }
    }
};

static void emit_fixed_litlen(BitWriter& bw, int sym) {
    if (sym <= 143)      bw.put_rev((uint32_t)(0x30 + sym), 8);
    else if (sym <= 255) bw.put_rev((uint32_t)(0x190 + (sym - 144)), 9);
    else if (sym <= 279) bw.put_rev((uint32_t)(sym - 256), 7);
    else                 bw.put_rev((uint32_t)(0xC0 + (sym - 280)), 8);
}

static constexpr uint16_t LEN_BASE[29] = {
    3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258
};
static constexpr uint8_t LEN_EXTRA[29] = {
    0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0
};
static constexpr uint16_t DIST_BASE[30] = {
    1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,
    1025,1537,2049,3073,4097,6145,8193,12289,16385,24577
};
static constexpr uint8_t DIST_EXTRA[30] = {
    0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13
};

static void emit_match(BitWriter& bw, int length, int dist) {
    int lcode = 28;
    for (int i = 0; i < 29; ++i) {
        int next_base = (i == 28) ? 259 : LEN_BASE[i + 1];
        if (length < next_base) { lcode = i; break; }
    }
    emit_fixed_litlen(bw, 257 + lcode);
    if (LEN_EXTRA[lcode] > 0) bw.put((uint32_t)(length - LEN_BASE[lcode]), LEN_EXTRA[lcode]);

    int dcode = 29;
    for (int i = 0; i < 30; ++i) {
        int next_base = (i == 29) ? 32769 : DIST_BASE[i + 1];
        if (dist < next_base) { dcode = i; break; }
    }
    bw.put_rev((uint32_t)dcode, 5);
    if (DIST_EXTRA[dcode] > 0) bw.put((uint32_t)(dist - DIST_BASE[dcode]), DIST_EXTRA[dcode]);
}

// ---------------------------------------------------------------------------
// RFC 1951 INFLATE (Uncompressed + Fixed Huffman + Dynamic Huffman)
// ---------------------------------------------------------------------------

struct BitReader {
    const uint8_t* p;
    size_t         len;
    size_t         pos = 0;
    uint32_t       bits = 0;
    int            nbits = 0;

    bool ensure(int count) {
        while (nbits < count) {
            if (pos >= len) return false;
            bits |= ((uint32_t)p[pos++]) << nbits;
            nbits += 8;
        }
        return true;
    }
    bool get(int count, uint32_t& val) {
        if (!ensure(count)) return false;
        val = bits & ((1u << count) - 1u);
        bits >>= count;
        nbits -= count;
        return true;
    }
    void align_byte() {
        int skip = nbits & 7;
        bits >>= skip;
        nbits -= skip;
    }
    bool read_bytes(uint8_t* dst, size_t n) {
        align_byte();
        size_t i = 0;
        while (i < n && nbits >= 8) {
            dst[i++] = (uint8_t)(bits & 0xFF);
            bits >>= 8;
            nbits -= 8;
        }
        if (pos + (n - i) > len) return false;
        std::memcpy(dst + i, p + pos, n - i);
        pos += (n - i);
        return true;
    }
};

struct HuffTable {
    static constexpr int MAX_BITS = 15;
    int count[MAX_BITS + 1] = {};
    std::vector<int> symbols;

    bool build(const uint8_t* lengths, int num_syms) {
        std::memset(count, 0, sizeof(count));
        for (int i = 0; i < num_syms; ++i) {
            if (lengths[i] > MAX_BITS) return false;
            if (lengths[i] > 0) count[lengths[i]]++;
        }
        int left = 1;
        for (int b = 1; b <= MAX_BITS; ++b) {
            left = (left << 1) - count[b];
            if (left < 0) return false;
        }
        int offsets[MAX_BITS + 1] = {};
        int total = 0;
        for (int b = 1; b <= MAX_BITS; ++b) {
            offsets[b] = total;
            total += count[b];
        }
        symbols.assign(total, 0);
        for (int i = 0; i < num_syms; ++i) {
            if (lengths[i] > 0) {
                symbols[offsets[lengths[i]]++] = i;
            }
        }
        return true;
    }

    bool decode(BitReader& br, int& sym) const {
        int code = 0, first = 0, index = 0;
        for (int len = 1; len <= MAX_BITS; ++len) {
            uint32_t bit = 0;
            if (!br.get(1, bit)) return false;
            code = (code << 1) | (int)bit;
            int c = count[len];
            if (code - c < first) {
                sym = symbols[index + (code - first)];
                return true;
            }
            index += c;
            first = (first + c) << 1;
        }
        return false;
    }
};

static bool inflate_raw(BitReader& br, std::vector<uint8_t>& out, size_t max_out) {
    uint32_t bfinal = 0;
    do {
        uint32_t btype = 0;
        if (!br.get(1, bfinal) || !br.get(2, btype)) return false;
        if (btype == 0) {
            uint8_t hdr[4];
            if (!br.read_bytes(hdr, 4)) return false;
            uint16_t len = (uint16_t)(hdr[0] | (hdr[1] << 8));
            uint16_t nlen = (uint16_t)(hdr[2] | (hdr[3] << 8));
            if ((uint16_t)(len ^ 0xFFFFu) != nlen) return false;
            if (out.size() + len > max_out) return false;
            size_t old_sz = out.size();
            out.resize(old_sz + len);
            if (len > 0 && !br.read_bytes(out.data() + old_sz, len)) return false;
        } else if (btype == 1 || btype == 2) {
            HuffTable litlen_tab, dist_tab;
            if (btype == 1) {
                uint8_t ll[288], dl[32];
                for (int i = 0; i <= 143; ++i) ll[i] = 8;
                for (int i = 144; i <= 255; ++i) ll[i] = 9;
                for (int i = 256; i <= 279; ++i) ll[i] = 7;
                for (int i = 280; i <= 287; ++i) ll[i] = 8;
                for (int i = 0; i < 32; ++i) dl[i] = 5;
                litlen_tab.build(ll, 288);
                dist_tab.build(dl, 32);
            } else {
                uint32_t hlit = 0, hdist = 0, hclen = 0;
                if (!br.get(5, hlit) || !br.get(5, hdist) || !br.get(4, hclen)) return false;
                hlit += 257;
                hdist += 1;
                hclen += 4;
                if (hlit > 286 || hdist > 30) return false;
                static constexpr int CL_ORDER[19] = {
                    16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15
                };
                uint8_t cl_lens[19] = {};
                for (uint32_t i = 0; i < hclen; ++i) {
                    uint32_t v = 0;
                    if (!br.get(3, v)) return false;
                    cl_lens[CL_ORDER[i]] = (uint8_t)v;
                }
                HuffTable cl_tab;
                if (!cl_tab.build(cl_lens, 19)) return false;

                std::vector<uint8_t> lengths(hlit + hdist, 0);
                uint32_t idx = 0;
                while (idx < hlit + hdist) {
                    int sym = 0;
                    if (!cl_tab.decode(br, sym)) return false;
                    if (sym < 16) {
                        lengths[idx++] = (uint8_t)sym;
                    } else if (sym == 16) {
                        if (idx == 0) return false;
                        uint32_t rep = 0;
                        if (!br.get(2, rep)) return false;
                        rep += 3;
                        uint8_t prev = lengths[idx - 1];
                        if (idx + rep > hlit + hdist) return false;
                        for (uint32_t k = 0; k < rep; ++k) lengths[idx++] = prev;
                    } else if (sym == 17) {
                        uint32_t rep = 0;
                        if (!br.get(3, rep)) return false;
                        rep += 3;
                        if (idx + rep > hlit + hdist) return false;
                        idx += rep;
                    } else if (sym == 18) {
                        uint32_t rep = 0;
                        if (!br.get(7, rep)) return false;
                        rep += 11;
                        if (idx + rep > hlit + hdist) return false;
                        idx += rep;
                    } else {
                        return false;
                    }
                }
                if (!litlen_tab.build(lengths.data(), (int)hlit)) return false;
                if (!dist_tab.build(lengths.data() + hlit, (int)hdist)) return false;
            }

            while (true) {
                int sym = 0;
                if (!litlen_tab.decode(br, sym)) return false;
                if (sym < 256) {
                    if (out.size() >= max_out) return false;
                    out.push_back((uint8_t)sym);
                } else if (sym == 256) {
                    break;
                } else if (sym <= 285) {
                    int lidx = sym - 257;
                    uint32_t extra = 0;
                    if (LEN_EXTRA[lidx] > 0 && !br.get(LEN_EXTRA[lidx], extra)) return false;
                    size_t length = LEN_BASE[lidx] + extra;
                    int dsym = 0;
                    if (!dist_tab.decode(br, dsym) || dsym >= 30) return false;
                    uint32_t dextra = 0;
                    if (DIST_EXTRA[dsym] > 0 && !br.get(DIST_EXTRA[dsym], dextra)) return false;
                    size_t dist = DIST_BASE[dsym] + dextra;
                    if (dist == 0 || dist > out.size() || out.size() + length > max_out) return false;
                    for (size_t k = 0; k < length; ++k) {
                        out.push_back(out[out.size() - dist]);
                    }
                } else {
                    return false;
                }
            }
        } else {
            return false;
        }
    } while (!bfinal);
    return true;
}

} // namespace

bool gzip_compress(const uint8_t* data, size_t len, std::vector<uint8_t>& out) {
    out.clear();
    out.reserve(len / 2 + 32);
    // 10-byte standard GZIP header (matches MT Ll/ۘ۫ۨ;)
    static constexpr uint8_t HDR[10] = { 0x1F, 0x8B, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
    out.insert(out.end(), HDR, HDR + 10);

    BitWriter bw{ out };
    // Single final block using Fixed Huffman (btype = 1) + fast LZ77 hash table
    bw.put(1, 1); // BFINAL = 1
    bw.put(1, 2); // BTYPE = 01 (Fixed Huffman)

    constexpr size_t HASH_BITS = 14;
    constexpr size_t HASH_SIZE = 1u << HASH_BITS;
    std::vector<int32_t> head(HASH_SIZE, -1);

    auto hash3 = [&](size_t i) -> uint32_t {
        uint32_t v = ((uint32_t)data[i] << 16) | ((uint32_t)data[i + 1] << 8) | data[i + 2];
        return ((v * 2654435761u) >> (32 - HASH_BITS)) & (HASH_SIZE - 1);
    };

    size_t i = 0;
    while (i < len) {
        int best_len = 0;
        int best_dist = 0;
        if (i + 3 <= len) {
            uint32_t h = hash3(i);
            int32_t prev = head[h];
            head[h] = (int32_t)i;
            if (prev >= 0 && (i - (size_t)prev) <= 32768) {
                size_t p = (size_t)prev;
                size_t max_l = std::min<size_t>(258, len - i);
                size_t ml = 0;
                while (ml < max_l && data[p + ml] == data[i + ml]) ++ml;
                if (ml >= 3) {
                    best_len = (int)ml;
                    best_dist = (int)(i - p);
                }
            }
        }
        if (best_len >= 3) {
            emit_match(bw, best_len, best_dist);
            for (int k = 1; k < best_len && (i + k + 3) <= len; ++k) {
                head[hash3(i + k)] = (int32_t)(i + k);
            }
            i += (size_t)best_len;
        } else {
            emit_fixed_litlen(bw, data[i]);
            ++i;
        }
    }
    emit_fixed_litlen(bw, 256); // EOB
    bw.flush();

    uint32_t crc = crc32_ieee(data, len);
    uint32_t isize = (uint32_t)(len & 0xFFFFFFFFu);
    for (int k = 0; k < 4; ++k) out.push_back((uint8_t)((crc >> (k * 8)) & 0xFF));
    for (int k = 0; k < 4; ++k) out.push_back((uint8_t)((isize >> (k * 8)) & 0xFF));
    return true;
}

bool gzip_decompress(const uint8_t* gz, size_t len, std::vector<uint8_t>& out, size_t max_out_size) {
    out.clear();
    if (len < 18 || gz[0] != 0x1F || gz[1] != 0x8B || gz[2] != 0x08) return false;
    uint8_t flg = gz[3];
    size_t pos = 10;
    if (flg & 0x04) { // FEXTRA
        if (pos + 2 > len) return false;
        uint16_t xlen = (uint16_t)(gz[pos] | (gz[pos + 1] << 8));
        pos += 2 + xlen;
        if (pos > len) return false;
    }
    if (flg & 0x08) { // FNAME
        while (pos < len && gz[pos] != 0) ++pos;
        if (pos >= len) return false;
        ++pos;
    }
    if (flg & 0x10) { // FCOMMENT
        while (pos < len && gz[pos] != 0) ++pos;
        if (pos >= len) return false;
        ++pos;
    }
    if (flg & 0x02) { // FHCRC
        pos += 2;
        if (pos > len) return false;
    }
    if (pos + 8 > len) return false;

    BitReader br{ gz + pos, len - pos - 8 };
    if (!inflate_raw(br, out, max_out_size)) return false;

    // Verify CRC32 + ISIZE trailer
    const uint8_t* tr = gz + (len - 8);
    uint32_t exp_crc = (uint32_t)tr[0] | ((uint32_t)tr[1] << 8) | ((uint32_t)tr[2] << 16) | ((uint32_t)tr[3] << 24);
    uint32_t exp_sz  = (uint32_t)tr[4] | ((uint32_t)tr[5] << 8) | ((uint32_t)tr[6] << 16) | ((uint32_t)tr[7] << 24);
    if (crc32_ieee(out.data(), out.size()) != exp_crc) return false;
    if ((uint32_t)(out.size() & 0xFFFFFFFFu) != exp_sz) return false;
    return true;
}

} // namespace mtqt
