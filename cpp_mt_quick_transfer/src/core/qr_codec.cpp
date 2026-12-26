#include "core/qr_codec.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wincodec.h>
#include <combaseapi.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <numeric>

namespace mtqt {

namespace {

// ============================================================
// ISO/IEC 18004 Tables (Versions 1..40, EC Levels L/M/Q/H)
// ============================================================

struct AlignInfo {
    int count;
    int pos[7];
};

constexpr AlignInfo kAlignTable[40] = {
    /* v 1 */ {0, {0, 0, 0, 0, 0, 0, 0}},
    /* v 2 */ {2, {6, 18, 0, 0, 0, 0, 0}},
    /* v 3 */ {2, {6, 22, 0, 0, 0, 0, 0}},
    /* v 4 */ {2, {6, 26, 0, 0, 0, 0, 0}},
    /* v 5 */ {2, {6, 30, 0, 0, 0, 0, 0}},
    /* v 6 */ {2, {6, 34, 0, 0, 0, 0, 0}},
    /* v 7 */ {3, {6, 22, 38, 0, 0, 0, 0}},
    /* v 8 */ {3, {6, 24, 42, 0, 0, 0, 0}},
    /* v 9 */ {3, {6, 26, 46, 0, 0, 0, 0}},
    /* v10 */ {3, {6, 28, 50, 0, 0, 0, 0}},
    /* v11 */ {3, {6, 30, 54, 0, 0, 0, 0}},
    /* v12 */ {3, {6, 32, 58, 0, 0, 0, 0}},
    /* v13 */ {3, {6, 34, 62, 0, 0, 0, 0}},
    /* v14 */ {4, {6, 26, 46, 66, 0, 0, 0}},
    /* v15 */ {4, {6, 26, 48, 70, 0, 0, 0}},
    /* v16 */ {4, {6, 26, 50, 74, 0, 0, 0}},
    /* v17 */ {4, {6, 30, 54, 78, 0, 0, 0}},
    /* v18 */ {4, {6, 30, 56, 82, 0, 0, 0}},
    /* v19 */ {4, {6, 30, 58, 86, 0, 0, 0}},
    /* v20 */ {4, {6, 34, 62, 90, 0, 0, 0}},
    /* v21 */ {5, {6, 28, 50, 72, 94, 0, 0}},
    /* v22 */ {5, {6, 26, 50, 74, 98, 0, 0}},
    /* v23 */ {5, {6, 30, 54, 78, 102, 0, 0}},
    /* v24 */ {5, {6, 28, 54, 80, 106, 0, 0}},
    /* v25 */ {5, {6, 32, 58, 84, 110, 0, 0}},
    /* v26 */ {5, {6, 30, 58, 86, 114, 0, 0}},
    /* v27 */ {5, {6, 34, 62, 90, 118, 0, 0}},
    /* v28 */ {6, {6, 26, 50, 74, 98, 122, 0}},
    /* v29 */ {6, {6, 30, 54, 78, 102, 126, 0}},
    /* v30 */ {6, {6, 26, 52, 78, 104, 130, 0}},
    /* v31 */ {6, {6, 30, 56, 82, 108, 134, 0}},
    /* v32 */ {6, {6, 34, 60, 86, 112, 138, 0}},
    /* v33 */ {6, {6, 30, 58, 86, 114, 142, 0}},
    /* v34 */ {6, {6, 34, 62, 90, 118, 146, 0}},
    /* v35 */ {7, {6, 30, 54, 78, 102, 126, 150}},
    /* v36 */ {7, {6, 24, 50, 76, 102, 128, 154}},
    /* v37 */ {7, {6, 28, 54, 80, 106, 132, 158}},
    /* v38 */ {7, {6, 32, 58, 84, 110, 136, 162}},
    /* v39 */ {7, {6, 26, 54, 82, 110, 138, 166}},
    /* v40 */ {7, {6, 30, 58, 86, 114, 142, 170}},
};

struct RsSpec {
    int ec_per_block;
    int g1_blocks;
    int g1_data;
    int g2_blocks;
    int g2_data;
};

// Indexed as kRsTable[version - 1][ec_idx], ec_idx: 0=L, 1=M, 2=Q, 3=H
constexpr RsSpec kRsTable[40][4] = {
    /* v 1 */ {{7,1,19,0,0}, {10,1,16,0,0}, {13,1,13,0,0}, {17,1,9,0,0}},
    /* v 2 */ {{10,1,34,0,0}, {16,1,28,0,0}, {22,1,22,0,0}, {28,1,16,0,0}},
    /* v 3 */ {{15,1,55,0,0}, {26,1,44,0,0}, {18,2,17,0,0}, {22,2,13,0,0}},
    /* v 4 */ {{20,1,80,0,0}, {18,2,32,0,0}, {26,2,24,0,0}, {16,4,9,0,0}},
    /* v 5 */ {{26,1,108,0,0}, {24,2,43,0,0}, {18,2,15,2,16}, {22,2,11,2,12}},
    /* v 6 */ {{18,2,68,0,0}, {16,4,27,0,0}, {24,4,19,0,0}, {28,4,15,0,0}},
    /* v 7 */ {{20,2,78,0,0}, {18,4,31,0,0}, {18,2,14,4,15}, {26,4,13,1,14}},
    /* v 8 */ {{24,2,97,0,0}, {22,2,38,2,39}, {22,4,18,2,19}, {26,4,14,2,15}},
    /* v 9 */ {{30,2,116,0,0}, {22,3,36,2,37}, {20,4,16,4,17}, {24,4,12,4,13}},
    /* v10 */ {{18,2,68,2,69}, {26,4,43,1,44}, {24,6,19,2,20}, {28,6,15,2,16}},
    /* v11 */ {{20,4,81,0,0}, {30,1,50,4,51}, {28,4,22,4,23}, {24,3,12,8,13}},
    /* v12 */ {{24,2,92,2,93}, {22,6,36,2,37}, {26,4,20,6,21}, {28,7,14,4,15}},
    /* v13 */ {{26,4,107,0,0}, {22,8,37,1,38}, {24,8,20,4,21}, {22,12,11,4,12}},
    /* v14 */ {{30,3,115,1,116}, {24,4,40,5,41}, {20,11,16,5,17}, {24,11,12,5,13}},
    /* v15 */ {{22,5,87,1,88}, {24,5,41,5,42}, {30,5,24,7,25}, {24,11,12,7,13}},
    /* v16 */ {{24,5,98,1,99}, {28,7,45,3,46}, {24,15,19,2,20}, {30,3,15,13,16}},
    /* v17 */ {{28,1,107,5,108}, {28,10,46,1,47}, {28,1,22,15,23}, {28,2,14,17,15}},
    /* v18 */ {{30,5,120,1,121}, {26,9,43,4,44}, {28,17,22,1,23}, {28,2,14,19,15}},
    /* v19 */ {{28,3,113,4,114}, {26,3,44,11,45}, {26,17,21,4,22}, {26,9,13,16,14}},
    /* v20 */ {{28,3,107,5,108}, {26,3,41,13,42}, {30,15,24,5,25}, {28,15,15,10,16}},
    /* v21 */ {{28,4,116,4,117}, {26,17,42,0,0}, {28,17,22,6,23}, {30,19,16,6,17}},
    /* v22 */ {{28,2,111,7,112}, {28,17,46,0,0}, {30,7,24,16,25}, {24,34,13,0,0}},
    /* v23 */ {{30,4,121,5,122}, {28,4,47,14,48}, {30,11,24,14,25}, {30,16,15,14,16}},
    /* v24 */ {{30,6,117,4,118}, {28,6,45,14,46}, {30,11,24,16,25}, {30,30,16,2,17}},
    /* v25 */ {{26,8,106,4,107}, {28,8,47,13,48}, {30,7,24,22,25}, {30,22,15,13,16}},
    /* v26 */ {{28,10,114,2,115}, {28,19,46,4,47}, {28,28,22,6,23}, {30,33,16,4,17}},
    /* v27 */ {{30,8,122,4,123}, {28,22,45,3,46}, {30,8,23,26,24}, {30,12,15,28,16}},
    /* v28 */ {{30,3,117,10,118}, {28,3,45,23,46}, {30,4,24,31,25}, {30,11,15,31,16}},
    /* v29 */ {{30,7,116,7,117}, {28,21,45,7,46}, {30,1,23,37,24}, {30,19,15,26,16}},
    /* v30 */ {{30,5,115,10,116}, {28,19,47,10,48}, {30,15,24,25,25}, {30,23,15,25,16}},
    /* v31 */ {{30,13,115,3,116}, {28,2,46,29,47}, {30,42,24,1,25}, {30,23,15,28,16}},
    /* v32 */ {{30,17,115,0,0}, {28,10,46,23,47}, {30,10,24,35,25}, {30,19,15,35,16}},
    /* v33 */ {{30,17,115,1,116}, {28,14,46,21,47}, {30,29,24,19,25}, {30,11,15,46,16}},
    /* v34 */ {{30,13,115,6,116}, {28,14,46,23,47}, {30,44,24,7,25}, {30,59,16,1,17}},
    /* v35 */ {{30,12,121,7,122}, {28,12,47,26,48}, {30,39,24,14,25}, {30,22,15,41,16}},
    /* v36 */ {{30,6,121,14,122}, {28,6,47,34,48}, {30,46,24,10,25}, {30,2,15,64,16}},
    /* v37 */ {{30,17,122,4,123}, {28,29,46,14,47}, {30,49,24,10,25}, {30,24,15,46,16}},
    /* v38 */ {{30,4,122,18,123}, {28,13,46,32,47}, {30,48,24,14,25}, {30,42,15,32,16}},
    /* v39 */ {{30,20,117,4,118}, {28,40,47,7,48}, {30,43,24,22,25}, {30,10,15,67,16}},
    /* v40 */ {{30,19,118,6,119}, {28,18,47,31,48}, {30,34,24,34,25}, {30,20,15,61,16}},
};

// Format 2-bit EC code <-> table index (0=L, 1=M, 2=Q, 3=H)
constexpr int kEcIdxToFormatBits[4] = { 1, 0, 3, 2 }; // L=01, M=00, Q=11, H=10
constexpr int kFormatBitsToEcIdx[4] = { 1, 0, 3, 2 }; // 00=M, 01=L, 10=H, 11=Q
constexpr char kEcChars[4] = { 'L', 'M', 'Q', 'H' };

// ============================================================
// GF(256) with primitive polynomial 0x11D (QR Code)
// ============================================================

struct Gf256 {
    uint8_t exp[512]{};
    uint8_t log[256]{};

    Gf256() {
        int x = 1;
        for (int i = 0; i < 255; ++i) {
            exp[i] = static_cast<uint8_t>(x);
            exp[i + 255] = static_cast<uint8_t>(x);
            log[x] = static_cast<uint8_t>(i);
            x <<= 1;
            if (x & 0x100) x ^= 0x11D;
        }
        exp[510] = exp[0];
        exp[511] = exp[1];
        log[0] = 0;
    }

    uint8_t mul(uint8_t a, uint8_t b) const {
        if (a == 0 || b == 0) return 0;
        return exp[log[a] + log[b]];
    }

    uint8_t div(uint8_t a, uint8_t b) const {
        if (a == 0) return 0;
        return exp[log[a] + 255 - log[b]];
    }

    uint8_t pow_alpha(int e) const {
        int m = ((e % 255) + 255) % 255;
        return exp[m];
    }
};

const Gf256& gf() {
    static const Gf256 g;
    return g;
}

std::vector<uint8_t> rs_encode(const uint8_t* data, size_t data_len, int ec_len) {
    const auto& g = gf();
    // Generator polynomial: prod_{i=0}^{ec_len-1} (x - alpha^i)
    // Stored highest-degree first with leading 1 omitted (poly[0..ec_len-1])
    std::vector<uint8_t> gen(ec_len + 1, 0);
    gen[0] = 1;
    for (int i = 0; i < ec_len; ++i) {
        uint8_t root = g.exp[i];
        for (int j = i + 1; j >= 1; --j) {
            gen[j] = gen[j] ^ g.mul(gen[j - 1], root);
        }
    }
    std::vector<uint8_t> rem(ec_len, 0);
    for (size_t i = 0; i < data_len; ++i) {
        uint8_t factor = data[i] ^ rem[0];
        memmove(rem.data(), rem.data() + 1, ec_len - 1);
        rem[ec_len - 1] = 0;
        if (factor != 0) {
            for (int j = 0; j < ec_len; ++j) {
                rem[j] ^= g.mul(gen[j + 1], factor);
            }
        }
    }
    return rem;
}

bool rs_decode(std::vector<uint8_t>& cw, int ec_len) {
    const auto& g = gf();
    const int n = static_cast<int>(cw.size());
    if (ec_len <= 0 || ec_len >= n || n > 255) return false;

    std::vector<uint8_t> S(ec_len, 0);
    bool has_error = false;
    for (int i = 0; i < ec_len; ++i) {
        uint8_t eval = 0;
        uint8_t x = g.exp[i];
        for (int j = 0; j < n; ++j) {
            eval = g.mul(eval, x) ^ cw[j];
        }
        S[i] = eval;
        if (eval != 0) has_error = true;
    }
    if (!has_error) return true;

    // Berlekamp-Massey algorithm
    std::vector<uint8_t> C(ec_len + 1, 0);
    std::vector<uint8_t> B(ec_len + 1, 0);
    C[0] = 1;
    B[0] = 1;
    int L = 0;
    int m = 1;
    uint8_t b = 1;

    for (int r = 0; r < ec_len; ++r) {
        uint8_t d = S[r];
        for (int i = 1; i <= L; ++i) {
            d ^= g.mul(C[i], S[r - i]);
        }
        if (d == 0) {
            ++m;
        } else {
            auto T = C;
            uint8_t coeff = g.div(d, b);
            for (int i = 0; i + m <= ec_len; ++i) {
                C[i + m] ^= g.mul(coeff, B[i]);
            }
            if (2 * L <= r) {
                L = r + 1 - L;
                B = std::move(T);
                b = d;
                m = 1;
            } else {
                ++m;
            }
        }
    }
    if (L == 0 || L > ec_len / 2) return false;

    // Chien search for roots X_k^{-1} = alpha^{-pos}
    std::vector<int> err_pos; // pos = power index from right (cw index = n - 1 - pos)
    err_pos.reserve(L);
    for (int pos = 0; pos < n; ++pos) {
        uint8_t x_inv = g.pow_alpha(-pos);
        uint8_t eval = 0;
        uint8_t x_pow = 1;
        for (int i = 0; i <= L; ++i) {
            eval ^= g.mul(C[i], x_pow);
            x_pow = g.mul(x_pow, x_inv);
        }
        if (eval == 0) {
            err_pos.push_back(pos);
        }
    }
    if (static_cast<int>(err_pos.size()) != L) return false;

    // Error evaluator polynomial Omega(x) = (S(x) * C(x)) mod x^{ec_len}
    std::vector<uint8_t> Omega(ec_len, 0);
    for (int i = 0; i < ec_len; ++i) {
        uint8_t sum = 0;
        for (int j = 0; j <= L && j <= i; ++j) {
            sum ^= g.mul(C[j], S[i - j]);
        }
        Omega[i] = sum;
    }

    // Forney algorithm: Y_k = X_k * Omega(X_k^{-1}) / C'(X_k^{-1})
    for (int pos : err_pos) {
        uint8_t x_k = g.pow_alpha(pos);
        uint8_t x_inv = g.pow_alpha(-pos);

        uint8_t num = 0;
        uint8_t xp = 1;
        for (int i = 0; i < ec_len; ++i) {
            num ^= g.mul(Omega[i], xp);
            xp = g.mul(xp, x_inv);
        }

        uint8_t den = 0;
        uint8_t xp2 = 1;
        uint8_t x_inv_sq = g.mul(x_inv, x_inv);
        for (int i = 1; i <= L; i += 2) {
            den ^= g.mul(C[i], xp2);
            xp2 = g.mul(xp2, x_inv_sq);
        }
        if (den == 0) return false;
        uint8_t mag = g.mul(x_k, g.div(num, den));
        cw[n - 1 - pos] ^= mag;
    }

    // Re-verify all syndromes == 0
    for (int i = 0; i < ec_len; ++i) {
        uint8_t eval = 0;
        uint8_t x = g.exp[i];
        for (int j = 0; j < n; ++j) {
            eval = g.mul(eval, x) ^ cw[j];
        }
        if (eval != 0) return false;
    }
    return true;
}

// ============================================================
// BCH Format & Version Codes + Function Module Mask
// ============================================================

int popcount32(uint32_t v) {
    int c = 0;
    while (v) { v &= (v - 1); ++c; }
    return c;
}

uint32_t encode_format_info(int ec_idx, int mask) {
    uint32_t data = static_cast<uint32_t>((kEcIdxToFormatBits[ec_idx] << 3) | (mask & 7));
    uint32_t d = data << 10;
    for (int i = 4; i >= 0; --i) {
        if (d & (1u << (i + 10))) d ^= (0x537u << i);
    }
    return ((data << 10) | d) ^ 0x5412u;
}

bool decode_format_info(uint32_t raw1, uint32_t raw2, int& out_ec_idx, int& out_mask) {
    int best_dist = 99;
    int best_ec = 0;
    int best_mask = 0;
    for (int ec = 0; ec < 4; ++ec) {
        for (int mask = 0; mask < 8; ++mask) {
            uint32_t code = encode_format_info(ec, mask);
            int d1 = popcount32(raw1 ^ code);
            int d2 = popcount32(raw2 ^ code);
            int d = std::min(d1, d2);
            if (d < best_dist) {
                best_dist = d;
                best_ec = ec;
                best_mask = mask;
            }
        }
    }
    if (best_dist <= 3) {
        out_ec_idx = best_ec;
        out_mask = best_mask;
        return true;
    }
    return false;
}

uint32_t encode_version_info(int version) {
    uint32_t d = static_cast<uint32_t>(version) << 12;
    for (int i = 5; i >= 0; --i) {
        if (d & (1u << (i + 12))) d ^= (0x1F25u << i);
    }
    return (static_cast<uint32_t>(version) << 12) | d;
}

int decode_version_info(uint32_t raw1, uint32_t raw2) {
    int best_dist = 99;
    int best_v = -1;
    for (int v = 7; v <= 40; ++v) {
        uint32_t code = encode_version_info(v);
        int d = std::min(popcount32(raw1 ^ code), popcount32(raw2 ^ code));
        if (d < best_dist) {
            best_dist = d;
            best_v = v;
        }
    }
    return best_dist <= 3 ? best_v : -1;
}

bool apply_mask_bit(int mask, int x, int y) {
    switch (mask) {
        case 0: return ((y + x) % 2) == 0;
        case 1: return (y % 2) == 0;
        case 2: return (x % 3) == 0;
        case 3: return ((y + x) % 3) == 0;
        case 4: return (((y / 2) + (x / 3)) % 2) == 0;
        case 5: return ((y * x) % 2 + (y * x) % 3) == 0;
        case 6: return ((((y * x) % 2) + ((y * x) % 3)) % 2) == 0;
        case 7: return ((((y + x) % 2) + ((y * x) % 3)) % 2) == 0;
        default: return false;
    }
}

std::vector<uint8_t> build_function_mask(int version) {
    int dim = 17 + 4 * version;
    std::vector<uint8_t> fn(static_cast<size_t>(dim) * dim, 0);
    auto mark = [&](int x, int y) {
        if (x >= 0 && y >= 0 && x < dim && y < dim) fn[static_cast<size_t>(y) * dim + x] = 1;
    };

    // Finder patterns + separators + format info areas
    for (int y = 0; y < 9; ++y)
        for (int x = 0; x < 9; ++x) mark(x, y); // TL
    for (int y = 0; y < 9; ++y)
        for (int x = dim - 8; x < dim; ++x) mark(x, y); // TR
    for (int y = dim - 8; y < dim; ++y)
        for (int x = 0; x < 9; ++x) mark(x, y); // BL

    // Timing patterns
    for (int i = 8; i < dim - 8; ++i) {
        mark(i, 6);
        mark(6, i);
    }

    // Alignment patterns
    const auto& al = kAlignTable[version - 1];
    for (int iy = 0; iy < al.count; ++iy) {
        for (int ix = 0; ix < al.count; ++ix) {
            if ((ix == 0 && iy == 0) || (ix == al.count - 1 && iy == 0) || (ix == 0 && iy == al.count - 1)) {
                continue;
            }
            int cx = al.pos[ix];
            int cy = al.pos[iy];
            for (int dy = -2; dy <= 2; ++dy)
                for (int dx = -2; dx <= 2; ++dx)
                    mark(cx + dx, cy + dy);
        }
    }

    // Version info areas (version >= 7)
    if (version >= 7) {
        for (int y = 0; y < 6; ++y)
            for (int x = dim - 11; x < dim - 8; ++x) mark(x, y);
        for (int y = dim - 11; y < dim - 8; ++y)
            for (int x = 0; x < 6; ++x) mark(x, y);
    }
    return fn;
}

// ============================================================
// QR Bitstream Data Decoder (Numeric / Alphanumeric / Byte / ECI)
// ============================================================

struct BitReader {
    const std::vector<uint8_t>& bytes;
    size_t bit_pos = 0;

    size_t remaining() const {
        return bit_pos < bytes.size() * 8 ? bytes.size() * 8 - bit_pos : 0;
    }

    bool read_bits(int count, uint32_t& out) {
        if (count < 0 || static_cast<size_t>(count) > remaining()) return false;
        uint32_t v = 0;
        for (int i = 0; i < count; ++i) {
            uint8_t b = bytes[bit_pos >> 3];
            uint32_t bit = (b >> (7 - (bit_pos & 7))) & 1u;
            v = (v << 1) | bit;
            ++bit_pos;
        }
        out = v;
        return true;
    }
};

constexpr const char* kAlnumChars = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ $%*+-./:";

bool decode_qr_data_bytes(const std::vector<uint8_t>& data, int version, std::string& out_text) {
    out_text.clear();
    BitReader br{ data, 0 };

    auto cci_bits = [&](int mode) -> int {
        int tier = (version <= 9) ? 0 : (version <= 26 ? 1 : 2);
        switch (mode) {
            case 1: { static const int t[3] = {10, 12, 14}; return t[tier]; } // Numeric
            case 2: { static const int t[3] = {9, 11, 13}; return t[tier]; }  // Alphanumeric
            case 4: { static const int t[3] = {8, 16, 16}; return t[tier]; }  // Byte
            case 8: { static const int t[3] = {8, 10, 12}; return t[tier]; }  // Kanji
            default: return 0;
        }
    };

    while (br.remaining() >= 4) {
        uint32_t mode = 0;
        if (!br.read_bits(4, mode)) break;
        if (mode == 0) {
            break; // Terminator
        } else if (mode == 7) {
            // ECI assignment number
            uint32_t first = 0;
            if (!br.read_bits(8, first)) return false;
            if ((first & 0x80) == 0) {
                // 1 byte
            } else if ((first & 0xC0) == 0x80) {
                uint32_t x = 0;
                if (!br.read_bits(8, x)) return false;
            } else if ((first & 0xE0) == 0xC0) {
                uint32_t x = 0;
                if (!br.read_bits(16, x)) return false;
            } else {
                return false;
            }
        } else if (mode == 5 || mode == 9) {
            // FNC1 first / second position
            continue;
        } else if (mode == 3) {
            // Structured append (16 bits header)
            uint32_t skip = 0;
            if (!br.read_bits(16, skip)) return false;
        } else if (mode == 1) {
            uint32_t count = 0;
            if (!br.read_bits(cci_bits(1), count)) return false;
            while (count >= 3) {
                uint32_t v = 0;
                if (!br.read_bits(10, v) || v >= 1000) return false;
                char buf[4];
                snprintf(buf, sizeof(buf), "%03u", v);
                out_text.append(buf, 3);
                count -= 3;
            }
            if (count == 2) {
                uint32_t v = 0;
                if (!br.read_bits(7, v) || v >= 100) return false;
                char buf[4];
                snprintf(buf, sizeof(buf), "%02u", v);
                out_text.append(buf, 2);
            } else if (count == 1) {
                uint32_t v = 0;
                if (!br.read_bits(4, v) || v >= 10) return false;
                out_text.push_back(static_cast<char>('0' + v));
            }
        } else if (mode == 2) {
            uint32_t count = 0;
            if (!br.read_bits(cci_bits(2), count)) return false;
            while (count >= 2) {
                uint32_t v = 0;
                if (!br.read_bits(11, v) || v >= 45 * 45) return false;
                out_text.push_back(kAlnumChars[v / 45]);
                out_text.push_back(kAlnumChars[v % 45]);
                count -= 2;
            }
            if (count == 1) {
                uint32_t v = 0;
                if (!br.read_bits(6, v) || v >= 45) return false;
                out_text.push_back(kAlnumChars[v]);
            }
        } else if (mode == 4) {
            uint32_t count = 0;
            if (!br.read_bits(cci_bits(4), count)) return false;
            if (br.remaining() < static_cast<size_t>(count) * 8) return false;
            for (uint32_t i = 0; i < count; ++i) {
                uint32_t b = 0;
                if (!br.read_bits(8, b)) return false;
                out_text.push_back(static_cast<char>(b));
            }
        } else if (mode == 8) {
            uint32_t count = 0;
            if (!br.read_bits(cci_bits(8), count)) return false;
            for (uint32_t i = 0; i < count; ++i) {
                uint32_t v = 0;
                if (!br.read_bits(13, v)) return false;
                uint32_t assembled = ((v / 0xC0) << 8) | (v % 0xC0);
                assembled += (assembled < 0x1F00) ? 0x8140 : 0xC140;
                out_text.push_back(static_cast<char>((assembled >> 8) & 0xFF));
                out_text.push_back(static_cast<char>(assembled & 0xFF));
            }
        } else {
            return false;
        }
    }
    return !out_text.empty();
}

// ============================================================
// Decode an already-sampled QR boolean matrix (dim x dim)
// ============================================================

bool decode_sampled_matrix(const std::vector<uint8_t>& grid, int dim, QrDecodeResult& res) {
    if (dim < 21 || ((dim - 17) % 4) != 0) return false;
    int version = (dim - 17) / 4;
    if (version < 1 || version > 40) return false;

    auto at = [&](int x, int y) -> uint8_t {
        return grid[static_cast<size_t>(y) * dim + x] ? 1u : 0u;
    };

    // Read format info copy 1 (TL) & copy 2 (BL+TR)
    auto read_format_both = [&](bool transpose) -> std::pair<uint32_t, uint32_t> {
        auto g = [&](int x, int y) -> uint32_t {
            return transpose ? at(y, x) : at(x, y);
        };
        static const int c1x[15] = {8, 8, 8, 8, 8, 8, 8, 8, 7, 5, 4, 3, 2, 1, 0};
        static const int c1y[15] = {0, 1, 2, 3, 4, 5, 7, 8, 8, 8, 8, 8, 8, 8, 8};
        uint32_t f1 = 0;
        for (int bit = 14; bit >= 0; --bit) {
            f1 = (f1 << 1) | g(c1x[bit], c1y[bit]);
        }
        uint32_t f2 = 0;
        for (int i = 0; i < 7; ++i) f2 = (f2 << 1) | g(8, dim - 1 - i);
        for (int i = 0; i < 8; ++i) f2 = (f2 << 1) | g(dim - 8 + i, 8);
        return { f1, f2 };
    };

    // Try both normal and transposed (handles mirrored/flipped finder orientation)
    for (int tr = 0; tr < 2; ++tr) {
        bool transpose = (tr == 1);
        auto [f1, f2] = read_format_both(transpose);
        int ec_idx = 0, mask = 0;
        if (!decode_format_info(f1, f2, ec_idx, mask)) continue;

        int eff_version = version;
        if (version >= 7) {
            auto g = [&](int x, int y) -> uint32_t {
                return transpose ? at(y, x) : at(x, y);
            };
            uint32_t v1 = 0, v2 = 0;
            for (int i = 17; i >= 0; --i) {
                int a = i / 3;
                int b = i % 3;
                v1 = (v1 << 1) | g(a, dim - 11 + b);
                v2 = (v2 << 1) | g(dim - 11 + b, a);
            }
            int dv = decode_version_info(v1, v2);
            if (dv >= 7 && dv <= 40 && dv == version) {
                eff_version = dv;
            }
        }

        auto fn_mask = build_function_mask(eff_version);
        const RsSpec& spec = kRsTable[eff_version - 1][ec_idx];
        int total_cw = spec.g1_blocks * (spec.g1_data + spec.ec_per_block) +
                       spec.g2_blocks * (spec.g2_data + spec.ec_per_block);

        // Extract codewords in zig-zag order
        std::vector<uint8_t> codewords;
        codewords.reserve(total_cw);
        uint8_t cur_byte = 0;
        int cur_bits = 0;
        bool upward = true;

        for (int x = dim - 1; x >= 1; x -= 2) {
            if (x == 6) x = 5; // skip vertical timing column
            for (int step = 0; step < dim; ++step) {
                int y = upward ? (dim - 1 - step) : step;
                for (int dx = 0; dx < 2; ++dx) {
                    int cx = x - dx;
                    if (fn_mask[static_cast<size_t>(y) * dim + cx]) continue;
                    uint8_t bit = transpose ? at(y, cx) : at(cx, y);
                    if (apply_mask_bit(mask, cx, y)) bit ^= 1u;
                    cur_byte = static_cast<uint8_t>((cur_byte << 1) | bit);
                    if (++cur_bits == 8) {
                        codewords.push_back(cur_byte);
                        cur_byte = 0;
                        cur_bits = 0;
                        if (static_cast<int>(codewords.size()) == total_cw) break;
                    }
                }
                if (static_cast<int>(codewords.size()) == total_cw) break;
            }
            if (static_cast<int>(codewords.size()) == total_cw) break;
            upward = !upward;
        }
        if (static_cast<int>(codewords.size()) < total_cw) continue;

        // De-interleave RS blocks
        int total_blocks = spec.g1_blocks + spec.g2_blocks;
        std::vector<std::vector<uint8_t>> blocks(total_blocks);
        for (int b = 0; b < total_blocks; ++b) {
            int dlen = (b < spec.g1_blocks) ? spec.g1_data : spec.g2_data;
            blocks[b].resize(dlen + spec.ec_per_block);
        }

        int max_data = std::max(spec.g1_data, spec.g2_data);
        size_t idx = 0;
        for (int i = 0; i < max_data; ++i) {
            for (int b = 0; b < total_blocks; ++b) {
                int dlen = (b < spec.g1_blocks) ? spec.g1_data : spec.g2_data;
                if (i < dlen) blocks[b][i] = codewords[idx++];
            }
        }
        for (int i = 0; i < spec.ec_per_block; ++i) {
            for (int b = 0; b < total_blocks; ++b) {
                int dlen = (b < spec.g1_blocks) ? spec.g1_data : spec.g2_data;
                blocks[b][dlen + i] = codewords[idx++];
            }
        }

        // Reed-Solomon error correction on each block
        bool all_ok = true;
        std::vector<uint8_t> data_bytes;
        for (int b = 0; b < total_blocks; ++b) {
            if (!rs_decode(blocks[b], spec.ec_per_block)) {
                all_ok = false;
                break;
            }
            int dlen = (b < spec.g1_blocks) ? spec.g1_data : spec.g2_data;
            data_bytes.insert(data_bytes.end(), blocks[b].begin(), blocks[b].begin() + dlen);
        }
        if (!all_ok) continue;

        std::string text;
        if (decode_qr_data_bytes(data_bytes, eff_version, text)) {
            res.ok = true;
            res.text = std::move(text);
            res.version = eff_version;
            res.ec_level = kEcChars[ec_idx];
            return true;
        }
    }
    return false;
}

// ============================================================
// Computer Vision: Binarization, Finder Patterns & Homography
// ============================================================

struct FinderPattern {
    float x = 0.0f;
    float y = 0.0f;
    float module_size = 0.0f;
    int   count = 1;
};

struct Homography {
    double h[9]{}; // maps (u, v) -> (x, y)

    void map(double u, double v, double& x, double& y) const {
        double w = h[6] * u + h[7] * v + h[8];
        if (std::abs(w) < 1e-12) w = 1e-12;
        x = (h[0] * u + h[1] * v + h[2]) / w;
        y = (h[3] * u + h[4] * v + h[5]) / w;
    }
};

// Solve 8x8 linear system to map 4 module-space points (u_i, v_i) to image points (x_i, y_i)
bool compute_homography(const double src[4][2], const double dst[4][2], Homography& out) {
    double A[8][9]{};
    for (int i = 0; i < 4; ++i) {
        double u = src[i][0], v = src[i][1];
        double x = dst[i][0], y = dst[i][1];
        A[2 * i][0] = u; A[2 * i][1] = v; A[2 * i][2] = 1;
        A[2 * i][3] = 0; A[2 * i][4] = 0; A[2 * i][5] = 0;
        A[2 * i][6] = -u * x; A[2 * i][7] = -v * x; A[2 * i][8] = x;

        A[2 * i + 1][0] = 0; A[2 * i + 1][1] = 0; A[2 * i + 1][2] = 0;
        A[2 * i + 1][3] = u; A[2 * i + 1][4] = v; A[2 * i + 1][5] = 1;
        A[2 * i + 1][6] = -u * y; A[2 * i + 1][7] = -v * y; A[2 * i + 1][8] = y;
    }

    for (int col = 0; col < 8; ++col) {
        int piv = col;
        for (int r = col + 1; r < 8; ++r) {
            if (std::abs(A[r][col]) > std::abs(A[piv][col])) piv = r;
        }
        if (std::abs(A[piv][col]) < 1e-10) return false;
        if (piv != col) {
            for (int c = col; c < 9; ++c) std::swap(A[col][c], A[piv][c]);
        }
        double div = A[col][col];
        for (int c = col; c < 9; ++c) A[col][c] /= div;
        for (int r = 0; r < 8; ++r) {
            if (r == col) continue;
            double f = A[r][col];
            for (int c = col; c < 9; ++c) A[r][c] -= f * A[col][c];
        }
    }
    for (int i = 0; i < 8; ++i) out.h[i] = A[i][8];
    out.h[8] = 1.0;
    return true;
}

bool check_ratio_11311(const int state[5]) {
    int total = state[0] + state[1] + state[2] + state[3] + state[4];
    if (total < 7) return false;
    float mod = total / 7.0f;
    float max_var = mod * 0.58f;
    return std::abs(mod - state[0]) < max_var &&
           std::abs(mod - state[1]) < max_var &&
           std::abs(3.0f * mod - state[2]) < 3.0f * max_var &&
           std::abs(mod - state[3]) < max_var &&
           std::abs(mod - state[4]) < max_var;
}

float cross_check_vertical(const uint8_t* bin, int w, int h, int start_y, int cx, int max_count, int orig_total) {
    int st[5] = {0, 0, 0, 0, 0};
    int y = start_y;
    while (y >= 0 && bin[y * w + cx]) { ++st[2]; --y; }
    if (y < 0) return -1.0f;
    while (y >= 0 && !bin[y * w + cx] && st[1] <= max_count) { ++st[1]; --y; }
    if (y < 0 || st[1] > max_count) return -1.0f;
    while (y >= 0 && bin[y * w + cx] && st[0] <= max_count) { ++st[0]; --y; }
    if (st[0] > max_count) return -1.0f;

    y = start_y + 1;
    while (y < h && bin[y * w + cx]) { ++st[2]; ++y; }
    if (y == h) return -1.0f;
    while (y < h && !bin[y * w + cx] && st[3] < max_count) { ++st[3]; ++y; }
    if (y == h || st[3] >= max_count) return -1.0f;
    while (y < h && bin[y * w + cx] && st[4] < max_count) { ++st[4]; ++y; }
    if (st[4] >= max_count) return -1.0f;

    int total = st[0] + st[1] + st[2] + st[3] + st[4];
    if (5 * std::abs(total - orig_total) >= 2 * orig_total) return -1.0f;
    if (!check_ratio_11311(st)) return -1.0f;
    return static_cast<float>(y - st[4] - st[3]) - st[2] / 2.0f;
}

float cross_check_horizontal(const uint8_t* bin, int w, int h, int start_x, int cy, int max_count, int orig_total) {
    if (cy < 0 || cy >= h) return -1.0f;
    int st[5] = {0, 0, 0, 0, 0};
    int x = start_x;
    while (x >= 0 && bin[cy * w + x]) { ++st[2]; --x; }
    if (x < 0) return -1.0f;
    while (x >= 0 && !bin[cy * w + x] && st[1] <= max_count) { ++st[1]; --x; }
    if (x < 0 || st[1] > max_count) return -1.0f;
    while (x >= 0 && bin[cy * w + x] && st[0] <= max_count) { ++st[0]; --x; }
    if (st[0] > max_count) return -1.0f;

    x = start_x + 1;
    while (x < w && bin[cy * w + x]) { ++st[2]; ++x; }
    if (x == w) return -1.0f;
    while (x < w && !bin[cy * w + x] && st[3] < max_count) { ++st[3]; ++x; }
    if (x == w || st[3] >= max_count) return -1.0f;
    while (x < w && bin[cy * w + x] && st[4] < max_count) { ++st[4]; ++x; }
    if (st[4] >= max_count) return -1.0f;

    int total = st[0] + st[1] + st[2] + st[3] + st[4];
    if (5 * std::abs(total - orig_total) >= 2 * orig_total) return -1.0f;
    if (!check_ratio_11311(st)) return -1.0f;
    return static_cast<float>(x - st[4] - st[3]) - st[2] / 2.0f;
}

bool cross_check_diagonal(const uint8_t* bin, int w, int h, int cy, int cx) {
    int st[5] = {0, 0, 0, 0, 0};
    int i = 0;
    while (cy >= i && cx >= i && bin[(cy - i) * w + (cx - i)]) { ++st[2]; ++i; }
    if (st[2] == 0) return false;
    while (cy >= i && cx >= i && !bin[(cy - i) * w + (cx - i)]) { ++st[1]; ++i; }
    if (st[1] == 0) return false;
    while (cy >= i && cx >= i && bin[(cy - i) * w + (cx - i)]) { ++st[0]; ++i; }
    if (st[0] == 0) return false;

    i = 1;
    while (cy + i < h && cx + i < w && bin[(cy + i) * w + (cx + i)]) { ++st[2]; ++i; }
    while (cy + i < h && cx + i < w && !bin[(cy + i) * w + (cx + i)]) { ++st[3]; ++i; }
    if (st[3] == 0) return false;
    while (cy + i < h && cx + i < w && bin[(cy + i) * w + (cx + i)]) { ++st[4]; ++i; }
    if (st[4] == 0) return false;
    return check_ratio_11311(st);
}

std::vector<FinderPattern> detect_finder_patterns(const uint8_t* bin, int w, int h) {
    std::vector<FinderPattern> patterns;
    int y_step = std::max(1, std::min(3, h / 120));

    auto try_register = [&](const int st[5], int y, int end_x) {
        int total = st[0] + st[1] + st[2] + st[3] + st[4];
        float cx = static_cast<float>(end_x - st[4] - st[3]) - st[2] / 2.0f;
        int cxi = static_cast<int>(cx);
        if (cxi < 0 || cxi >= w) return;
        float cy = cross_check_vertical(bin, w, h, y, cxi, st[2], total);
        if (cy < 0.0f) return;
        cx = cross_check_horizontal(bin, w, h, cxi, static_cast<int>(cy), st[2], total);
        if (cx < 0.0f) return;
        if (!cross_check_diagonal(bin, w, h, static_cast<int>(cy), static_cast<int>(cx))) return;

        float mod = total / 7.0f;
        for (auto& fp : patterns) {
            if (std::abs(cy - fp.y) <= mod && std::abs(cx - fp.x) <= mod) {
                float mdiff = std::abs(mod - fp.module_size);
                if (mdiff <= 1.0f || mdiff <= fp.module_size) {
                    int nc = fp.count + 1;
                    fp.x = (fp.count * fp.x + cx) / nc;
                    fp.y = (fp.count * fp.y + cy) / nc;
                    fp.module_size = (fp.count * fp.module_size + mod) / nc;
                    fp.count = nc;
                    return;
                }
            }
        }
        patterns.push_back({ cx, cy, mod, 1 });
    };

    for (int y = y_step - 1; y < h; y += y_step) {
        int st[5] = {0, 0, 0, 0, 0};
        int cur = 0;
        const uint8_t* row = bin + y * w;
        for (int x = 0; x < w; ++x) {
            if (row[x]) {
                if ((cur & 1) == 1) ++cur;
                ++st[cur];
            } else {
                if ((cur & 1) == 0) {
                    if (cur == 4) {
                        if (check_ratio_11311(st)) {
                            try_register(st, y, x);
                            st[0] = st[2]; st[1] = st[3]; st[2] = st[4];
                            st[3] = 1; st[4] = 0;
                            cur = 3;
                        } else {
                            st[0] = st[2]; st[1] = st[3]; st[2] = st[4];
                            st[3] = 1; st[4] = 0;
                            cur = 3;
                        }
                    } else {
                        ++st[++cur];
                    }
                } else {
                    ++st[cur];
                }
            }
        }
        if (check_ratio_11311(st)) {
            try_register(st, y, w);
        }
    }

    // Sort by confirmation count descending, keep top candidates
    std::sort(patterns.begin(), patterns.end(), [](const FinderPattern& a, const FinderPattern& b) {
        return a.count > b.count;
    });
    if (patterns.size() > 16) patterns.resize(16);
    return patterns;
}

// Search near expected alignment pattern center (1:1:1 dark-light-dark-light-dark)
bool find_alignment_pattern(const uint8_t* bin, int w, int h, float est_x, float est_y,
                            float mod_size, float& out_x, float& out_y) {
    int radius = std::max(6, static_cast<int>(mod_size * 5.0f));
    int min_x = std::max(0, static_cast<int>(est_x) - radius);
    int max_x = std::min(w - 1, static_cast<int>(est_x) + radius);
    int min_y = std::max(0, static_cast<int>(est_y) - radius);
    int max_y = std::min(h - 1, static_cast<int>(est_y) + radius);

    auto check_111 = [&](const int st[3]) -> bool {
        float tol = mod_size * 0.65f;
        return std::abs(st[0] - mod_size) < tol &&
               std::abs(st[1] - mod_size) < tol &&
               std::abs(st[2] - mod_size) < tol;
    };

    float best_dist = 1e9f;
    bool found = false;

    for (int dy = 0; dy <= (max_y - min_y); ++dy) {
        int y = static_cast<int>(est_y) + ((dy & 1) ? ((dy + 1) / 2) : -(dy / 2));
        if (y < min_y || y > max_y) continue;
        const uint8_t* row = bin + y * w;

        int x = min_x;
        while (x <= max_x && !row[x]) ++x;
        int st[3] = {0, 0, 0};
        int cur = 0;
        for (; x <= max_x; ++x) {
            if (row[x]) {
                if (cur == 1) {
                    ++st[1];
                } else if (cur == 2) {
                    if (check_111(st)) {
                        float cx = static_cast<float>(x - st[2]) - st[1] / 2.0f;
                        // Vertical check
                        int cxi = static_cast<int>(cx);
                        int vst[3] = {0, 0, 0};
                        int yy = y;
                        while (yy >= min_y && bin[yy * w + cxi]) { ++vst[1]; --yy; }
                        while (yy >= min_y && !bin[yy * w + cxi]) { ++vst[0]; --yy; }
                        yy = y + 1;
                        while (yy <= max_y && bin[yy * w + cxi]) { ++vst[1]; ++yy; }
                        while (yy <= max_y && !bin[yy * w + cxi]) { ++vst[2]; ++yy; }
                        if (check_111(vst)) {
                            float cy = static_cast<float>(yy - vst[2]) - vst[1] / 2.0f;
                            float d = std::hypot(cx - est_x, cy - est_y);
                            if (d < best_dist) {
                                best_dist = d;
                                out_x = cx;
                                out_y = cy;
                                found = true;
                            }
                        }
                    }
                    st[0] = st[2]; st[1] = 1; st[2] = 0;
                    cur = 1;
                } else {
                    ++st[++cur];
                }
            } else {
                if (cur == 1) ++cur;
                ++st[cur];
            }
        }
    }
    return found;
}

bool sample_and_decode(const uint8_t* bin, int w, int h,
                       const FinderPattern& tl, const FinderPattern& tr, const FinderPattern& bl,
                       QrDecodeResult& res) {
    float mod_size = (tl.module_size + tr.module_size + bl.module_size) / 3.0f;
    if (mod_size < 0.8f) return false;

    float d_top = std::hypot(tr.x - tl.x, tr.y - tl.y);
    float d_left = std::hypot(bl.x - tl.x, bl.y - tl.y);
    int est_dim = static_cast<int>(std::round(((d_top + d_left) / (2.0f * mod_size)) + 7.0f));

    // Snap to nearest valid 4*v + 17 dimension, and try adjacent versions if borderline
    int base_dim = est_dim;
    int rem = (base_dim - 17) % 4;
    if (rem == 1) base_dim -= 1;
    else if (rem == 2) base_dim += 2;
    else if (rem == 3) base_dim += 1;

    int dims_to_try[3] = { base_dim, base_dim - 4, base_dim + 4 };
    for (int di = 0; di < 3; ++di) {
        int dim = dims_to_try[di];
        if (dim < 21 || dim > 177 || ((dim - 17) % 4) != 0) continue;
        int version = (dim - 17) / 4;

        // Projected 4th point (bottom-right)
        float br_x = tr.x - tl.x + bl.x;
        float br_y = tr.y - tl.y + bl.y;

        std::vector<Homography> transforms;

        // 1. If version >= 2, try refined alignment pattern homography first
        if (version >= 2) {
            float align_mod = static_cast<float>(dim - 7) + 0.5f;
            float frac = (align_mod - 3.5f) / static_cast<float>(dim - 7);
            float est_ax = tl.x + (tr.x - tl.x) * frac + (bl.x - tl.x) * frac;
            float est_ay = tl.y + (tr.y - tl.y) * frac + (bl.y - tl.y) * frac;
            float ax = 0, ay = 0;
            if (find_alignment_pattern(bin, w, h, est_ax, est_ay, mod_size, ax, ay)) {
                double src[4][2] = {
                    { 3.5, 3.5 },
                    { dim - 3.5, 3.5 },
                    { 3.5, dim - 3.5 },
                    { align_mod, align_mod }
                };
                double dst[4][2] = {
                    { tl.x, tl.y },
                    { tr.x, tr.y },
                    { bl.x, bl.y },
                    { ax, ay }
                };
                Homography H;
                if (compute_homography(src, dst, H)) transforms.push_back(H);
            }
        }

        // 2. Pure affine homography from 3 finder centers
        {
            double src[4][2] = {
                { 3.5, 3.5 },
                { dim - 3.5, 3.5 },
                { 3.5, dim - 3.5 },
                { dim - 3.5, dim - 3.5 }
            };
            double dst[4][2] = {
                { tl.x, tl.y },
                { tr.x, tr.y },
                { bl.x, bl.y },
                { br_x, br_y }
            };
            Homography H;
            if (compute_homography(src, dst, H)) transforms.push_back(H);
        }

        for (const auto& H : transforms) {
            // Try 1-point center sampling, then 3x3 sub-module majority vote
            for (int mode = 0; mode < 2; ++mode) {
                std::vector<uint8_t> grid(static_cast<size_t>(dim) * dim, 0);
                bool oob = false;
                for (int y = 0; y < dim; ++y) {
                    for (int x = 0; x < dim; ++x) {
                        if (mode == 0) {
                            double px, py;
                            H.map(x + 0.5, y + 0.5, px, py);
                            int ix = static_cast<int>(std::floor(px));
                            int iy = static_cast<int>(std::floor(py));
                            if (ix < 0 || iy < 0 || ix >= w || iy >= h) {
                                oob = true;
                                break;
                            }
                            grid[static_cast<size_t>(y) * dim + x] = bin[iy * w + ix];
                        } else {
                            int votes = 0;
                            int valid = 0;
                            for (int sy = -1; sy <= 1; ++sy) {
                                for (int sx = -1; sx <= 1; ++sx) {
                                    double px, py;
                                    H.map(x + 0.5 + sx * 0.22, y + 0.5 + sy * 0.22, px, py);
                                    int ix = static_cast<int>(std::floor(px));
                                    int iy = static_cast<int>(std::floor(py));
                                    if (ix >= 0 && iy >= 0 && ix < w && iy < h) {
                                        votes += bin[iy * w + ix];
                                        ++valid;
                                    }
                                }
                            }
                            if (valid == 0) { oob = true; break; }
                            grid[static_cast<size_t>(y) * dim + x] = (votes * 2 >= valid) ? 1u : 0u;
                        }
                    }
                    if (oob) break;
                }
                if (oob) continue;

                if (decode_sampled_matrix(grid, dim, res)) {
                    double cx0, cy0, cx1, cy1, cx2, cy2, cx3, cy3;
                    H.map(0, 0, cx0, cy0);
                    H.map(dim, 0, cx1, cy1);
                    H.map(dim, dim, cx2, cy2);
                    H.map(0, dim, cx3, cy3);
                    res.corners[0][0] = static_cast<float>(cx0); res.corners[0][1] = static_cast<float>(cy0);
                    res.corners[1][0] = static_cast<float>(cx1); res.corners[1][1] = static_cast<float>(cy1);
                    res.corners[2][0] = static_cast<float>(cx2); res.corners[2][1] = static_cast<float>(cy2);
                    res.corners[3][0] = static_cast<float>(cx3); res.corners[3][1] = static_cast<float>(cy3);
                    return true;
                }
            }
        }
    }
    return false;
}

bool decode_binary_image(const uint8_t* bin, int w, int h, QrDecodeResult& res) {
    auto patterns = detect_finder_patterns(bin, w, h);
    if (patterns.size() < 3) return false;

    int limit = static_cast<int>(std::min<size_t>(patterns.size(), 10));
    for (int i = 0; i < limit; ++i) {
        for (int j = i + 1; j < limit; ++j) {
            for (int k = j + 1; k < limit; ++k) {
                const FinderPattern* pts[3] = { &patterns[i], &patterns[j], &patterns[k] };
                // Check module size consistency
                float m_min = std::min({ pts[0]->module_size, pts[1]->module_size, pts[2]->module_size });
                float m_max = std::max({ pts[0]->module_size, pts[1]->module_size, pts[2]->module_size });
                if (m_max > m_min * 1.8f) continue;

                // Identify the right-angle vertex (top-left) by largest opposite edge (hypotenuse)
                auto dist2 = [](const FinderPattern* a, const FinderPattern* b) {
                    float dx = a->x - b->x, dy = a->y - b->y;
                    return dx * dx + dy * dy;
                };
                float d01 = dist2(pts[0], pts[1]);
                float d12 = dist2(pts[1], pts[2]);
                float d02 = dist2(pts[0], pts[2]);

                const FinderPattern *tl = nullptr, *p1 = nullptr, *p2 = nullptr;
                if (d12 >= d01 && d12 >= d02) { tl = pts[0]; p1 = pts[1]; p2 = pts[2]; }
                else if (d02 >= d01 && d02 >= d12) { tl = pts[1]; p1 = pts[0]; p2 = pts[2]; }
                else { tl = pts[2]; p1 = pts[0]; p2 = pts[1]; }

                float leg1 = std::sqrt(dist2(tl, p1));
                float leg2 = std::sqrt(dist2(tl, p2));
                if (leg1 < 10.0f || leg2 < 10.0f) continue;
                float ratio = std::max(leg1, leg2) / std::min(leg1, leg2);
                if (ratio > 1.45f) continue;

                // Check angle is roughly right-angle (|cos(theta)| < 0.35)
                float v1x = p1->x - tl->x, v1y = p1->y - tl->y;
                float v2x = p2->x - tl->x, v2y = p2->y - tl->y;
                float cos_t = (v1x * v2x + v1y * v2y) / (leg1 * leg2);
                if (std::abs(cos_t) > 0.38f) continue;

                // Orient TR and BL using 2D cross product (screen Y grows downward: TL->TR x TL->BL > 0)
                float cross = v1x * v2y - v1y * v2x;
                const FinderPattern* tr = (cross > 0.0f) ? p1 : p2;
                const FinderPattern* bl = (cross > 0.0f) ? p2 : p1;

                if (sample_and_decode(bin, w, h, *tl, *tr, *bl, res)) {
                    return true;
                }
            }
        }
    }
    return false;
}

std::vector<uint8_t> binarize_adaptive(const uint8_t* gray, int w, int h, int stride, int block_radius, int bias) {
    // Integral image for O(1) box mean
    std::vector<uint64_t> sat(static_cast<size_t>(w + 1) * (h + 1), 0);
    for (int y = 0; y < h; ++y) {
        uint64_t row_sum = 0;
        const uint8_t* src = gray + static_cast<size_t>(y) * stride;
        uint64_t* dst = sat.data() + static_cast<size_t>(y + 1) * (w + 1);
        const uint64_t* prev = sat.data() + static_cast<size_t>(y) * (w + 1);
        for (int x = 0; x < w; ++x) {
            row_sum += src[x];
            dst[x + 1] = prev[x + 1] + row_sum;
        }
    }

    std::vector<uint8_t> bin(static_cast<size_t>(w) * h, 0);
    for (int y = 0; y < h; ++y) {
        int y0 = std::max(0, y - block_radius);
        int y1 = std::min(h, y + block_radius + 1);
        const uint8_t* src = gray + static_cast<size_t>(y) * stride;
        uint8_t* dst = bin.data() + static_cast<size_t>(y) * w;
        for (int x = 0; x < w; ++x) {
            int x0 = std::max(0, x - block_radius);
            int x1 = std::min(w, x + block_radius + 1);
            uint64_t sum = sat[static_cast<size_t>(y1) * (w + 1) + x1]
                         - sat[static_cast<size_t>(y0) * (w + 1) + x1]
                         - sat[static_cast<size_t>(y1) * (w + 1) + x0]
                         + sat[static_cast<size_t>(y0) * (w + 1) + x0];
            uint64_t cnt = static_cast<uint64_t>(x1 - x0) * (y1 - y0);
            int thresh = static_cast<int>(sum / cnt) - bias;
            dst[x] = (static_cast<int>(src[x]) < thresh) ? 1u : 0u;
        }
    }
    return bin;
}

std::vector<uint8_t> binarize_otsu(const uint8_t* gray, int w, int h, int stride) {
    uint64_t hist[256]{};
    for (int y = 0; y < h; ++y) {
        const uint8_t* row = gray + static_cast<size_t>(y) * stride;
        for (int x = 0; x < w; ++x) ++hist[row[x]];
    }
    double total = static_cast<double>(w) * h;
    double sum = 0.0;
    for (int i = 0; i < 256; ++i) sum += i * static_cast<double>(hist[i]);

    double sumB = 0.0, wB = 0.0, max_var = -1.0;
    int thresh = 128;
    for (int t = 0; t < 256; ++t) {
        wB += static_cast<double>(hist[t]);
        if (wB == 0.0) continue;
        double wF = total - wB;
        if (wF == 0.0) break;
        sumB += t * static_cast<double>(hist[t]);
        double mB = sumB / wB;
        double mF = (sum - sumB) / wF;
        double var = wB * wF * (mB - mF) * (mB - mF);
        if (var > max_var) {
            max_var = var;
            thresh = t;
        }
    }

    std::vector<uint8_t> bin(static_cast<size_t>(w) * h, 0);
    for (int y = 0; y < h; ++y) {
        const uint8_t* row = gray + static_cast<size_t>(y) * stride;
        uint8_t* dst = bin.data() + static_cast<size_t>(y) * w;
        for (int x = 0; x < w; ++x) dst[x] = (row[x] <= thresh) ? 1u : 0u;
    }
    return bin;
}

bool decode_gray_single_scale(const uint8_t* gray, int w, int h, int stride, QrDecodeResult& res) {
    int min_dim = std::min(w, h);
    if (min_dim < 21) return false;

    // 1. Otsu global threshold (fastest & cleanest for screenshots / generated QR / high contrast)
    {
        auto bin = binarize_otsu(gray, w, h, stride);
        if (decode_binary_image(bin.data(), w, h, res)) return true;
    }

    // 2. Adaptive threshold (medium window, ideal for webcam & uneven lighting)
    {
        int r = std::clamp(min_dim / 12, 8, 64);
        auto bin = binarize_adaptive(gray, w, h, stride, r, 5);
        if (decode_binary_image(bin.data(), w, h, res)) return true;
    }

    // 3. Adaptive threshold (larger window, ideal for large finder modules)
    {
        int r = std::clamp(min_dim / 5, 16, 128);
        auto bin = binarize_adaptive(gray, w, h, stride, r, 3);
        if (decode_binary_image(bin.data(), w, h, res)) return true;
    }

    // 4. Inverted Otsu (handles dark-mode inverted QR codes!)
    {
        auto bin = binarize_otsu(gray, w, h, stride);
        for (auto& b : bin) b ^= 1u;
        if (decode_binary_image(bin.data(), w, h, res)) return true;
    }

    return false;
}

} // namespace

// ============================================================
// Public QR Decoder API
// ============================================================

QrDecodeResult decode_qr_from_gray(const uint8_t* gray, int width, int height, int stride) {
    QrDecodeResult res;
    if (!gray || width < 21 || height < 21) return res;
    if (stride <= 0) stride = width;

    // If image is huge (e.g. 4K screenshot), try downscaled pyramid first for speed, then full res
    int max_dim = std::max(width, height);
    if (max_dim > 1200) {
        double scale = 1000.0 / max_dim;
        int dw = std::max(21, static_cast<int>(width * scale));
        int dh = std::max(21, static_cast<int>(height * scale));
        std::vector<uint8_t> small_img(static_cast<size_t>(dw) * dh);
        for (int y = 0; y < dh; ++y) {
            int sy = static_cast<int>(y / scale);
            const uint8_t* src = gray + static_cast<size_t>(sy) * stride;
            uint8_t* dst = small_img.data() + static_cast<size_t>(y) * dw;
            for (int x = 0; x < dw; ++x) {
                dst[x] = src[static_cast<int>(x / scale)];
            }
        }
        if (decode_gray_single_scale(small_img.data(), dw, dh, dw, res)) {
            for (int i = 0; i < 4; ++i) {
                res.corners[i][0] = static_cast<float>(res.corners[i][0] / scale);
                res.corners[i][1] = static_cast<float>(res.corners[i][1] / scale);
            }
            return res;
        }
    }

    if (decode_gray_single_scale(gray, width, height, stride, res)) {
        return res;
    }

    // If image is very small (e.g. 1px-per-module QR), upscale 3x nearest-neighbor and retry
    if (max_dim < 200) {
        int factor = 3;
        int uw = width * factor;
        int uh = height * factor;
        std::vector<uint8_t> up(static_cast<size_t>(uw) * uh);
        for (int y = 0; y < uh; ++y) {
            const uint8_t* src = gray + static_cast<size_t>(y / factor) * stride;
            uint8_t* dst = up.data() + static_cast<size_t>(y) * uw;
            for (int x = 0; x < uw; ++x) dst[x] = src[x / factor];
        }
        if (decode_gray_single_scale(up.data(), uw, uh, uw, res)) {
            for (int i = 0; i < 4; ++i) {
                res.corners[i][0] /= factor;
                res.corners[i][1] /= factor;
            }
            return res;
        }
    }

    return res;
}

QrDecodeResult decode_qr_from_bgra(const uint8_t* bgra, int width, int height, int stride) {
    if (!bgra || width < 21 || height < 21) return {};
    if (stride <= 0) stride = width * 4;
    std::vector<uint8_t> gray(static_cast<size_t>(width) * height);
    for (int y = 0; y < height; ++y) {
        const uint8_t* row = bgra + static_cast<size_t>(y) * stride;
        uint8_t* dst = gray.data() + static_cast<size_t>(y) * width;
        for (int x = 0; x < width; ++x) {
            uint32_t b = row[x * 4 + 0];
            uint32_t g = row[x * 4 + 1];
            uint32_t r = row[x * 4 + 2];
            dst[x] = static_cast<uint8_t>((r * 77 + g * 150 + b * 29) >> 8);
        }
    }
    return decode_qr_from_gray(gray.data(), width, height, width);
}

QrDecodeResult decode_qr_from_file(const std::wstring& file_path, std::string* err) {
    QrDecodeResult res;
    HRESULT hr_com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool uninit = SUCCEEDED(hr_com);

    IWICImagingFactory* factory = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&factory));
    if (FAILED(hr) || !factory) {
        if (err) *err = "WIC 初始化失败";
        if (uninit) CoUninitialize();
        return res;
    }

    IWICBitmapDecoder* decoder = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* converter = nullptr;

    hr = factory->CreateDecoderFromFilename(file_path.c_str(), nullptr, GENERIC_READ,
                                            WICDecodeMetadataCacheOnDemand, &decoder);
    if (SUCCEEDED(hr) && decoder) {
        hr = decoder->GetFrame(0, &frame);
    }
    if (SUCCEEDED(hr) && frame) {
        hr = factory->CreateFormatConverter(&converter);
    }
    if (SUCCEEDED(hr) && converter) {
        hr = converter->Initialize(frame, GUID_WICPixelFormat32bppBGRA,
                                   WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
    }
    if (SUCCEEDED(hr) && converter) {
        UINT w = 0, h = 0;
        converter->GetSize(&w, &h);
        if (w >= 21 && h >= 21 && w <= 8192 && h <= 8192) {
            std::vector<uint8_t> buf(static_cast<size_t>(w) * h * 4);
            hr = converter->CopyPixels(nullptr, w * 4, static_cast<UINT>(buf.size()), buf.data());
            if (SUCCEEDED(hr)) {
                res = decode_qr_from_bgra(buf.data(), static_cast<int>(w), static_cast<int>(h), static_cast<int>(w * 4));
            }
        }
    } else if (err) {
        *err = "无法读取图片文件";
    }

    if (converter) converter->Release();
    if (frame) frame->Release();
    if (decoder) decoder->Release();
    factory->Release();
    if (uninit) CoUninitialize();
    return res;
}

QrDecodeResult decode_qr_from_hbitmap(void* hbitmap_ptr) {
    HBITMAP hbm = static_cast<HBITMAP>(hbitmap_ptr);
    if (!hbm) return {};
    BITMAP bm{};
    if (!GetObjectW(hbm, sizeof(bm), &bm) || bm.bmWidth < 21 || bm.bmHeight < 21) return {};

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = bm.bmWidth;
    bmi.bmiHeader.biHeight = -bm.bmHeight; // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    std::vector<uint8_t> pixels(static_cast<size_t>(bm.bmWidth) * bm.bmHeight * 4);
    HDC hdc = GetDC(nullptr);
    int rows = GetDIBits(hdc, hbm, 0, bm.bmHeight, pixels.data(), &bmi, DIB_RGB_COLORS);
    ReleaseDC(nullptr, hdc);
    if (rows == 0) return {};
    return decode_qr_from_bgra(pixels.data(), bm.bmWidth, bm.bmHeight, bm.bmWidth * 4);
}

// ============================================================
// Public QR Encoder API (ISO/IEC 18004 Byte Mode, V1..V40)
// ============================================================

QrMatrix encode_qr_matrix(const std::string& utf8_text, int ec_level) {
    QrMatrix empty;
    if (utf8_text.empty() || ec_level < 0 || ec_level > 3) return empty;

    // Choose smallest version that fits Byte-mode payload
    int version = 0;
    for (int v = 1; v <= 40; ++v) {
        const RsSpec& sp = kRsTable[v - 1][ec_level];
        int data_cap_bytes = sp.g1_blocks * sp.g1_data + sp.g2_blocks * sp.g2_data;
        int cci = (v <= 9) ? 8 : 16;
        size_t needed_bits = 4 + static_cast<size_t>(cci) + utf8_text.size() * 8;
        if (needed_bits <= static_cast<size_t>(data_cap_bytes) * 8) {
            version = v;
            break;
        }
    }
    if (version == 0) return empty;

    const RsSpec& spec = kRsTable[version - 1][ec_level];
    int data_cap = spec.g1_blocks * spec.g1_data + spec.g2_blocks * spec.g2_data;

    // Pack bitstream: Mode=0100 (Byte), CCI, payload bytes, terminator, pad bytes 0xEC / 0x11
    std::vector<uint8_t> data_cw;
    data_cw.reserve(data_cap);
    uint8_t cur = 0;
    int bits = 0;
    auto push_bits = [&](uint32_t val, int count) {
        for (int i = count - 1; i >= 0; --i) {
            cur = static_cast<uint8_t>((cur << 1) | ((val >> i) & 1u));
            if (++bits == 8) {
                data_cw.push_back(cur);
                cur = 0;
                bits = 0;
            }
        }
    };

    push_bits(0x4, 4);
    push_bits(static_cast<uint32_t>(utf8_text.size()), version <= 9 ? 8 : 16);
    for (unsigned char c : utf8_text) push_bits(c, 8);

    size_t rem_bits = static_cast<size_t>(data_cap) * 8 - (data_cw.size() * 8 + bits);
    push_bits(0, static_cast<int>(std::min<size_t>(4, rem_bits)));
    if (bits > 0) push_bits(0, 8 - bits);
    const uint8_t pad[2] = { 0xEC, 0x11 };
    int pi = 0;
    while (static_cast<int>(data_cw.size()) < data_cap) {
        data_cw.push_back(pad[pi++ & 1]);
    }

    // Split into RS blocks & generate EC codewords
    int total_blocks = spec.g1_blocks + spec.g2_blocks;
    std::vector<std::vector<uint8_t>> dblocks(total_blocks);
    std::vector<std::vector<uint8_t>> eblocks(total_blocks);
    size_t off = 0;
    for (int b = 0; b < total_blocks; ++b) {
        int dlen = (b < spec.g1_blocks) ? spec.g1_data : spec.g2_data;
        dblocks[b].assign(data_cw.begin() + off, data_cw.begin() + off + dlen);
        off += dlen;
        eblocks[b] = rs_encode(dblocks[b].data(), dblocks[b].size(), spec.ec_per_block);
    }

    // Interleave final codeword stream
    std::vector<uint8_t> final_cw;
    int max_d = std::max(spec.g1_data, spec.g2_data);
    for (int i = 0; i < max_d; ++i) {
        for (int b = 0; b < total_blocks; ++b) {
            if (i < static_cast<int>(dblocks[b].size())) final_cw.push_back(dblocks[b][i]);
        }
    }
    for (int i = 0; i < spec.ec_per_block; ++i) {
        for (int b = 0; b < total_blocks; ++b) {
            final_cw.push_back(eblocks[b][i]);
        }
    }

    // Build base matrix with function patterns
    int dim = 17 + 4 * version;
    auto fn_mask = build_function_mask(version);
    std::vector<uint8_t> base(static_cast<size_t>(dim) * dim, 0);
    auto setm = [&](std::vector<uint8_t>& m, int x, int y, uint8_t v) {
        if (x >= 0 && y >= 0 && x < dim && y < dim) m[static_cast<size_t>(y) * dim + x] = v;
    };

    auto draw_finder = [&](int ox, int oy) {
        for (int dy = -1; dy <= 7; ++dy) {
            for (int dx = -1; dx <= 7; ++dx) {
                int adx = std::abs(dx - 3), ady = std::abs(dy - 3);
                int md = std::max(adx, ady);
                uint8_t dark = (md == 0 || md == 1 || md == 3) ? 1u : 0u;
                if (dx < 0 || dx > 6 || dy < 0 || dy > 6) dark = 0;
                setm(base, ox + dx, oy + dy, dark);
            }
        }
    };
    draw_finder(0, 0);
    draw_finder(dim - 7, 0);
    draw_finder(0, dim - 7);

    // Timing patterns
    for (int i = 8; i < dim - 8; ++i) {
        uint8_t dark = ((i & 1) == 0) ? 1u : 0u;
        setm(base, i, 6, dark);
        setm(base, 6, i, dark);
    }
    setm(base, 8, dim - 8, 1); // Dark module

    // Alignment patterns
    const auto& al = kAlignTable[version - 1];
    for (int iy = 0; iy < al.count; ++iy) {
        for (int ix = 0; ix < al.count; ++ix) {
            if ((ix == 0 && iy == 0) || (ix == al.count - 1 && iy == 0) || (ix == 0 && iy == al.count - 1)) continue;
            int cx = al.pos[ix], cy = al.pos[iy];
            for (int dy = -2; dy <= 2; ++dy)
                for (int dx = -2; dx <= 2; ++dx)
                    setm(base, cx + dx, cy + dy, (std::max(std::abs(dx), std::abs(dy)) != 1) ? 1u : 0u);
        }
    }

    // Version info
    if (version >= 7) {
        uint32_t vbits = encode_version_info(version);
        for (int i = 0; i < 18; ++i) {
            uint8_t b = (vbits >> i) & 1u;
            int a = i / 3, c = i % 3;
            setm(base, a, dim - 11 + c, b);
            setm(base, dim - 11 + c, a, b);
        }
    }

    // Place data bits (unmasked)
    std::vector<uint8_t> unmasked = base;
    size_t bit_idx = 0;
    size_t total_bits = final_cw.size() * 8;
    bool upward = true;
    for (int x = dim - 1; x >= 1; x -= 2) {
        if (x == 6) x = 5;
        for (int step = 0; step < dim; ++step) {
            int y = upward ? (dim - 1 - step) : step;
            for (int dx = 0; dx < 2; ++dx) {
                int cx = x - dx;
                if (fn_mask[static_cast<size_t>(y) * dim + cx]) continue;
                uint8_t b = 0;
                if (bit_idx < total_bits) {
                    b = (final_cw[bit_idx >> 3] >> (7 - (bit_idx & 7))) & 1u;
                    ++bit_idx;
                }
                setm(unmasked, cx, y, b);
            }
        }
        upward = !upward;
    }

    auto write_format = [&](std::vector<uint8_t>& m, int mask) {
        uint32_t f = encode_format_info(ec_level, mask);
        static const int c1x[15] = {8, 8, 8, 8, 8, 8, 8, 8, 7, 5, 4, 3, 2, 1, 0};
        static const int c1y[15] = {0, 1, 2, 3, 4, 5, 7, 8, 8, 8, 8, 8, 8, 8, 8};
        for (int bit = 0; bit < 15; ++bit) {
            uint8_t v = (f >> bit) & 1u;
            setm(m, c1x[bit], c1y[bit], v);
        }
        for (int i = 0; i < 7; ++i) setm(m, 8, dim - 1 - i, (f >> (14 - i)) & 1u);
        for (int i = 0; i < 8; ++i) setm(m, dim - 8 + i, 8, (f >> (7 - i)) & 1u);
    };

    auto eval_penalty = [&](const std::vector<uint8_t>& m) -> int {
        int pen = 0;
        // Rule 1: adjacent same-color runs
        for (int y = 0; y < dim; ++y) {
            int run = 1;
            for (int x = 1; x < dim; ++x) {
                if (m[y * dim + x] == m[y * dim + x - 1]) ++run;
                else { if (run >= 5) pen += run - 2; run = 1; }
            }
            if (run >= 5) pen += run - 2;
        }
        for (int x = 0; x < dim; ++x) {
            int run = 1;
            for (int y = 1; y < dim; ++y) {
                if (m[y * dim + x] == m[(y - 1) * dim + x]) ++run;
                else { if (run >= 5) pen += run - 2; run = 1; }
            }
            if (run >= 5) pen += run - 2;
        }
        // Rule 2: 2x2 blocks
        for (int y = 0; y < dim - 1; ++y) {
            for (int x = 0; x < dim - 1; ++x) {
                uint8_t v = m[y * dim + x];
                if (v == m[y * dim + x + 1] && v == m[(y + 1) * dim + x] && v == m[(y + 1) * dim + x + 1]) pen += 3;
            }
        }
        // Rule 4: dark ratio balance
        int dark = 0;
        for (uint8_t v : m) dark += v;
        int pct = (dark * 100) / (dim * dim);
        pen += (std::abs(pct - 50) / 5) * 10;
        return pen;
    };

    int best_pen = std::numeric_limits<int>::max();
    std::vector<uint8_t> best_grid;
    for (int mask = 0; mask < 8; ++mask) {
        auto cand = unmasked;
        for (int y = 0; y < dim; ++y) {
            for (int x = 0; x < dim; ++x) {
                if (!fn_mask[static_cast<size_t>(y) * dim + x] && apply_mask_bit(mask, x, y)) {
                    cand[static_cast<size_t>(y) * dim + x] ^= 1u;
                }
            }
        }
        write_format(cand, mask);
        int p = eval_penalty(cand);
        if (p < best_pen) {
            best_pen = p;
            best_grid = std::move(cand);
        }
    }

    QrMatrix out;
    out.size = dim;
    out.modules = std::move(best_grid);
    return out;
}

} // namespace mtqt
