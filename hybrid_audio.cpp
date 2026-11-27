// ============================================================================
// hybrid_audio_compressor.cpp — v3 full source dump
// C++17, single file. Build: g++ -std=c++17 -O2 hybrid_audio_compressor.cpp
//
// v3 changes over v2 (all in the DWT path):
//   * Zero-run-length tokens in DWT residual streams (JPEG2000-style):
//       symbol 0   = single zero residual
//       symbol 254 = ZRUN: zero run of (next_byte + 2), 2..256
//       symbol 255 = BIGVAL: uint16 LE zigzag value follows
//   * Per-context APCT bypass: encoder picks fold+XOR-delta or raw per
//     context stream, stores a 1-byte flag; decoder applies only if set.
//   * Three-way context split (own Huffman table each):
//       ctx0 = finest detail band  [n/2, n)
//       ctx1 = deeper detail bands [n>>depth, n/2)
//       ctx2 = low/approximation band [0, n>>depth)
//
// Stream format:
// magic 'AH', version 3, quality, sample_rate, total_samples
// NUM_MODES*3 shared canonical Huffman tables
// per block:
//   non-DWT: mode | raw_len(16) | comp_len(16) | backend | comp bytes
//   DWT:     mode | hdr_len(16) | hdr raw | { apct_flag | raw_len |
//              comp_len | backend | comp } x 3 contexts
//
// Entropy backends: 0 RAW, 1 RLE, 2 HUFF
// ============================================================================

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <random>
#include <vector>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

class AudioCompressor {
public:
    enum QualityMode : uint8_t {
        QUALITY_MASTER = 0, // lossless (raw int16 path)
        QUALITY_STUDIO = 1,
        QUALITY_HIGH = 2,
        QUALITY_STANDARD = 3,
        QUALITY_MOBILE = 4,
        QUALITY_LOW = 5
    };

    enum Mode : uint8_t {
        MODE_RAW = 0,
        MODE_MDCT = 1,
        MODE_LPC = 2,
        MODE_CARRIER = 3,
        MODE_NOISE = 4,
        MODE_DWT = 5,
        NUM_MODES = 6
    };

    enum Backend : uint8_t { BACKEND_RAW = 0, BACKEND_RLE = 1, BACKEND_HUFF = 2 };

private:
    static constexpr size_t BLOCK = 512;
    static constexpr size_t MDCT_N = 1024;
    static constexpr size_t MAX_PEAKS = 8;
    static constexpr size_t LPC_ORDER = 12;
    static constexpr size_t ENV_SEGS = 16;
    static constexpr size_t DWT_MIN_LEN = 16;

    static constexpr size_t NUM_CONTEXTS = 3; // DWT band contexts
    static constexpr uint8_t TOK_ZRUN = 254;  // zero-run escape
    static constexpr uint8_t TOK_BIGVAL = 255; // 2-byte zigzag escape
    static constexpr int32_t TOK_MAXZZ = 253; // max zigzag in a plain symbol

    // ------------------------------------------------------------------
    // little-endian helpers
    // ------------------------------------------------------------------
    static void put16(std::vector<uint8_t>& v, uint16_t x) {
        v.push_back(uint8_t(x & 0xFF)); v.push_back(uint8_t(x >> 8));
    }
    static void put32(std::vector<uint8_t>& v, uint32_t x) {
        put16(v, uint16_t(x & 0xFFFF)); put16(v, uint16_t(x >> 16));
    }
    static uint16_t get16(const std::vector<uint8_t>& v, size_t& pos) {
        uint16_t x = uint16_t(v[pos] | (v[pos + 1] << 8)); pos += 2; return x;
    }
    static uint32_t get32(const std::vector<uint8_t>& v, size_t& pos) {
        uint32_t x = get16(v, pos); return x | (uint32_t(get16(v, pos)) << 16);
    }
    static int16_t clamp16(float x) {
        return int16_t(std::lround(std::clamp(x, -32768.0f, 32767.0f)));
    }

    // zigzag map <-> int32 residual
    static uint32_t zigzag(int32_t r) {
        return uint32_t((r << 1) ^ (r >> 31));
    }
    static int32_t unzigzag(uint32_t z) {
        return int32_t((z >> 1) ^ (~(z & 1) + 1));
    }

    // ==================================================================
    // HUFFMAN (canonical, two-pass static; one table per (mode, ctx))
    // ==================================================================
    struct HuffNode {
        uint32_t freq = 0;
        int32_t left = -1, right = -1;
        int32_t sym = -1;
    };

    struct DecTable {
        uint32_t nsym = 0;
        uint8_t sym[256];
        uint8_t len[256];
        uint32_t first_code[33] = {0};
        uint32_t count[33] = {0};
        uint32_t offset[33] = {0};
        uint8_t sym_sorted[256];
    };

    static void build_codes(const uint32_t freq[256],
                            uint32_t code[256], uint8_t len[256]) {
        for (int s = 0; s < 256; ++s) { code[s] = 0; len[s] = 0; }
        int nsym = 0;
        for (int s = 0; s < 256; ++s) if (freq[s]) ++nsym;
        if (nsym == 0) return;
        if (nsym == 1) {
            for (int s = 0; s < 256; ++s) if (freq[s]) { len[s] = 1; code[s] = 0; break; }
            return;
        }
        std::vector<HuffNode> nodes;
        std::vector<int> heap;
        for (int s = 0; s < 256; ++s)
            if (freq[s]) { nodes.push_back({freq[s], -1, -1, s}); heap.push_back(int(nodes.size()) - 1); }
        auto cmp = [&](int a, int b) { return nodes[a].freq > nodes[b].freq; };
        std::make_heap(heap.begin(), heap.end(), cmp);
        while (heap.size() > 1) {
            std::pop_heap(heap.begin(), heap.end(), cmp); int a = heap.back(); heap.pop_back();
            std::pop_heap(heap.begin(), heap.end(), cmp); int b = heap.back(); heap.pop_back();
            nodes.push_back({nodes[a].freq + nodes[b].freq, a, b, -1});
            heap.push_back(int(nodes.size()) - 1);
            std::push_heap(heap.begin(), heap.end(), cmp);
        }
        uint8_t depth[256] = {0};
        std::vector<std::pair<int, int>> stack{{int(nodes.size()) - 1, 0}};
        while (!stack.empty()) {
            auto [n, d] = stack.back(); stack.pop_back();
            if (nodes[n].sym >= 0) { depth[nodes[n].sym] = uint8_t(d); continue; }
            stack.push_back({nodes[n].left, d + 1});
            stack.push_back({nodes[n].right, d + 1});
        }
        int syms[256], n = 0;
        for (int s = 0; s < 256; ++s) if (depth[s]) syms[n++] = s;
        std::sort(syms, syms + n, [&](int a, int b) {
            return depth[a] != depth[b] ? depth[a] < depth[b] : a < b; });
        uint32_t next = 0; int prev = 0;
        for (int i = 0; i < n; ++i) {
            int L = depth[syms[i]];
            next <<= (L - prev); prev = L;
            len[syms[i]] = uint8_t(L);
            code[syms[i]] = next++;
        }
    }

    static void serialize_table(const uint8_t len[256], std::vector<uint8_t>& out) {
        int nsym = 0;
        for (int s = 0; s < 256; ++s) if (len[s]) ++nsym;
        put16(out, uint16_t(nsym));
        for (int s = 0; s < 256; ++s)
            if (len[s]) { out.push_back(uint8_t(s)); put16(out, len[s]); }
    }

    static bool deserialize_table(const std::vector<uint8_t>& v, size_t& pos,
                                  DecTable& t) {
        t.nsym = get16(v, pos);
        if (t.nsym == 0 || t.nsym > 256) return false;
        for (uint32_t i = 0; i < t.nsym; ++i) {
            t.sym[i] = v[pos++];
            t.len[i] = uint8_t(get16(v, pos));
            if (t.len[i] == 0 || t.len[i] > 32) return false;
        }
        std::vector<uint32_t> order(t.nsym);
        for (uint32_t i = 0; i < t.nsym; ++i) order[i] = i;
        std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
            return t.len[a] != t.len[b] ? t.len[a] < t.len[b] : t.sym[a] < t.sym[b]; });
        for (uint32_t l = 1; l <= 32; ++l) { t.count[l] = 0; t.first_code[l] = 0; }
        uint32_t code = 0;
        for (uint32_t l = 1; l <= 32; ++l) {
            t.first_code[l] = code;
            code = (code + t.count[l]) << 1;
        }
        uint32_t acc = 0;
        for (uint32_t l = 1; l <= 32; ++l) { t.offset[l] = acc; acc += t.count[l]; }
        uint32_t idx[33];
        for (uint32_t l = 1; l <= 32; ++l) idx[l] = t.offset[l];
        for (uint32_t i = 0; i < t.nsym; ++i) {
            uint32_t l = t.len[order[i]];
            t.sym_sorted[idx[l]++] = t.sym[order[i]];
        }
        return true;
    }

    static std::vector<uint8_t> pack(const std::vector<uint8_t>& data,
                                     const uint32_t code[256], const uint8_t len[256]) {
        std::vector<uint8_t> bits;
        uint32_t acc = 0; int nbits = 0;
        for (uint8_t b : data) {
            acc = (acc << len[b]) | code[b];
            nbits += len[b];
            while (nbits >= 8) { bits.push_back(uint8_t(acc >> (nbits - 8))); nbits -= 8; }
        }
        if (nbits > 0) bits.push_back(uint8_t(acc << (8 - nbits)));
        return bits;
    }

    static std::vector<uint8_t> unpack(const DecTable& t, const uint8_t* bits,
                                       size_t blen, size_t expect) {
        std::vector<uint8_t> out;
        out.reserve(expect);
        uint32_t cur = 0; int cl = 0;
        for (size_t i = 0; i < blen && out.size() < expect; ++i) {
            for (int b = 7; b >= 0 && out.size() < expect; --b) {
                cur = (cur << 1) | ((bits[i] >> b) & 1);
                ++cl;
                if (cl > 32) { cur = 0; cl = 0; continue; }
                if (t.count[cl] && cur >= t.first_code[cl] &&
                    cur - t.first_code[cl] < t.count[cl]) {
                    out.push_back(t.sym_sorted[t.offset[cl] + cur - t.first_code[cl]]);
                    cur = 0; cl = 0;
                }
            }
        }
        return out;
    }

    // ==================================================================
    // RLE (escape-free control-byte format)
    // c <= 127 : copy next c literals
    // c >= 128 : repeat next byte (c - 126) times (2..129)
    // ==================================================================
    static std::vector<uint8_t> rle_encode(const std::vector<uint8_t>& d) {
        std::vector<uint8_t> out;
        size_t i = 0;
        std::vector<uint8_t> lit;
        auto flush_lit = [&]() {
            while (!lit.empty()) {
                size_t n = std::min<size_t>(lit.size(), 127);
                out.push_back(uint8_t(n));
                out.insert(out.end(), lit.begin(), lit.begin() + n);
                lit.erase(lit.begin(), lit.begin() + n);
            }
        };
        while (i < d.size()) {
            size_t run = 1;
            while (i + run < d.size() && d[i + run] == d[i] && run < 129) ++run;
            if (run >= 3) {
                flush_lit();
                out.push_back(uint8_t(126 + run));
                out.push_back(d[i]);
                i += run;
            } else {
                for (size_t j = 0; j < run; ++j) lit.push_back(d[i + j]);
                i += run;
            }
        }
        flush_lit();
        return out;
    }
    static std::vector<uint8_t> rle_decode(const uint8_t* p, size_t n, size_t expect) {
        std::vector<uint8_t> out;
        out.reserve(expect);
        size_t i = 0;
        while (i < n && out.size() < expect) {
            uint8_t c = p[i++];
            if (c <= 127) {
                size_t cnt = std::min<size_t>(c, n - i);
                out.insert(out.end(), p + i, p + i + cnt); i += cnt;
            } else {
                if (i >= n) break;
                out.insert(out.end(), size_t(c - 126), p[i]); ++i;
            }
        }
        return out;
    }

    // ==================================================================
    // APCT reversible byte transform (fold + XOR-delta), mod 256
    // ==================================================================
    static constexpr uint8_t FOLD_OFF = 0x37;
    static std::vector<uint8_t> apct_encode(const std::vector<uint8_t>& d) {
        std::vector<uint8_t> o(d.size());
        uint8_t prev = 0;
        for (size_t i = 0; i < d.size(); ++i) {
            uint8_t f = uint8_t(d[i] + FOLD_OFF);
            o[i] = uint8_t(f ^ prev);
            prev = f;
        }
        return o;
    }
    static std::vector<uint8_t> apct_decode(const std::vector<uint8_t>& d) {
        std::vector<uint8_t> o(d.size());
        uint8_t prev = 0;
        for (size_t i = 0; i < d.size(); ++i) {
            uint8_t f = uint8_t(d[i] ^ prev);
            o[i] = uint8_t(f - FOLD_OFF);
            prev = f;
        }
        return o;
    }

    // ==================================================================
    // PSYCHOACOUSTIC MODEL
    // ==================================================================
    class Psychoacoustic {
        static constexpr size_t BANDS = 24;
        static float hz_to_bark(float f) {
            return 13.0f * std::atan(0.00076f * f)
                 + 3.5f * std::atan(std::pow(f / 7500.0f, 2.0f));
        }
        static float abs_threshold_db(float f) {
            float x = f / 1000.0f;
            float t = 3.64f * std::pow(x, -0.8f)
                    - 6.5f * std::exp(-0.6f * (x - 3.3f) * (x - 3.3f))
                    + 1.0e-3f * std::pow(x, 4.0f);
            return std::max(t, -5.0f);
        }
    public:
        static float spreading_db(float dz) {
            dz = std::abs(dz);
            return 15.81f + 7.5f * (dz + 0.474f)
                 - 17.5f * std::sqrt(1.0f + (dz + 0.474f) * (dz + 0.474f));
        }
        static std::vector<float> masking_thresholds_db(
                const std::vector<float>& coeffs, float sample_rate) {
            const size_t K = coeffs.size();
            const float nyq = sample_rate * 0.5f;
            std::vector<float> band_energy(BANDS, 0.0f);
            std::vector<int> band_count(BANDS, 0);
            std::vector<float> band_freq(BANDS);
            for (size_t b = 0; b < BANDS; ++b)
                band_freq[b] = 229.0f * (std::pow(2.0f, float(b) / 3.0f) - 1.0f);
            for (size_t k = 0; k < K; ++k) {
                float freq = (float(k) + 0.5f) * nyq / float(K);
                size_t b = 0;
                while (b + 1 < BANDS && band_freq[b + 1] < freq) ++b;
                band_energy[b] += coeffs[k] * coeffs[k];
                band_count[b] += 1;
            }
            std::vector<float> spl(BANDS, -120.0f);
            for (size_t b = 0; b < BANDS; ++b)
                if (band_count[b] > 0)
                    spl[b] = 90.0f + 10.0f * std::log10(
                        std::max(band_energy[b] / band_count[b], 1e-12f));
            std::vector<float> spread(BANDS, -120.0f);
            for (size_t i = 0; i < BANDS; ++i) {
                if (spl[i] <= -119.0f) continue;
                float bi = hz_to_bark(band_freq[i]);
                for (size_t j = 0; j < BANDS; ++j) {
                    float bj = hz_to_bark(band_freq[j]);
                    spread[j] = std::max(spread[j], spl[i] + spreading_db(bj - bi));
                }
            }
            std::vector<float> thr(K);
            for (size_t k = 0; k < K; ++k) {
                float freq = (float(k) + 0.5f) * nyq / float(K);
                size_t b = 0;
                while (b + 1 < BANDS && band_freq[b + 1] < freq) ++b;
                thr[k] = std::max(spread[b], abs_threshold_db(freq));
            }
            return thr;
        }
        static std::vector<float> perceptual_weights(
                const std::vector<float>& coeffs, float sample_rate,
                float quality_factor) {
            auto thr = masking_thresholds_db(coeffs, sample_rate);
            std::vector<float> w(coeffs.size(), 1.0f);
            for (size_t k = 0; k < coeffs.size(); ++k) {
                float level_db = 20.0f * std::log10(std::abs(coeffs[k]) + 1e-10f);
                float margin = level_db - thr[k];
                float wi = (margin > 0.0f) ? 1.0f + margin / 12.0f : 1.0f;
                w[k] = std::clamp(wi, 1.0f, 8.0f) *
                       (1.0f + (1.0f - quality_factor) * 0.5f);
            }
            return w;
        }
    };

    // ==================================================================
    // MDCT
    // ==================================================================
    class MDCT {
        size_t N;
        std::vector<float> table;
        std::vector<float> win;
    public:
        explicit MDCT(size_t n = MDCT_N) : N(n) {
            table.resize((N / 2) * N);
            for (size_t k = 0; k < N / 2; ++k)
                for (size_t n2 = 0; n2 < N; ++n2)
                    table[k * N + n2] = std::cos(
                        M_PI / (2.0f * N) * (2.0f * n2 + 1.0f + N / 2.0f)
                                            * (2.0f * k + 1.0f));
            win.resize(N);
            for (size_t n2 = 0; n2 < N; ++n2)
                win[n2] = std::sin(M_PI * (n2 + 0.5f) / N);
        }
        size_t coeffs() const { return N / 2; }
        void forward(const float* frame, float* out) const {
            for (size_t k = 0; k < N / 2; ++k) {
                float s = 0.0f;
                const float* t = &table[k * N];
                for (size_t n2 = 0; n2 < N; ++n2) s += frame[n2] * t[n2];
                out[k] = s;
            }
        }
        void inverse(const float* in, float* out) const {
            std::fill(out, out + N, 0.0f);
            for (size_t k = 0; k < N / 2; ++k) {
                float c = in[k] * (2.0f / N);
                const float* t = &table[k * N];
                for (size_t n2 = 0; n2 < N; ++n2) out[n2] += c * t[n2];
            }
            for (size_t n2 = 0; n2 < N; ++n2) out[n2] *= win[n2];
        }
    };

    // ==================================================================
    // DWT: LeGall 5/3 integer lifting, adaptive depth (reversible)
    // ==================================================================
    static void dwt53_level(std::vector<int32_t>& x, size_t n) {
        size_t half = n / 2;
        for (size_t i = 0; i + 1 < half; ++i)
            x[half + i] -= (x[i] + x[i + 1]) >> 1;
        x[n - 1] -= x[half - 1];
        for (size_t i = 0; i + 1 < half; ++i)
            x[i] += (x[half + i] + x[half + i + 1] + 2) >> 2;
        x[half - 1] += (x[half] + 2) >> 2;
    }
    static void idwt53_level(std::vector<int32_t>& x, size_t n) {
        size_t half = n / 2;
        for (size_t i = 0; i + 1 < half; ++i)
            x[i] -= (x[half + i] + x[half + i + 1] + 2) >> 2;
        x[half - 1] -= (x[half] + 2) >> 2;
        for (size_t i = 0; i + 1 < half; ++i)
            x[half + i] += (x[i] + x[i + 1]) >> 1;
        x[n - 1] += x[half - 1];
    }
    static size_t dwt_depth_for(size_t n) {
        size_t depth = 0, m = n;
        while (m >= DWT_MIN_LEN && (m / 2) >= 2) { m /= 2; ++depth; }
        return depth;
    }
    static void dwt_forward(std::vector<int32_t>& x, size_t n) {
        size_t depth = dwt_depth_for(n), m = n;
        for (size_t d = 0; d < depth; ++m /= 2, ++d) dwt53_level(x, m);
    }
    static void dwt_inverse(std::vector<int32_t>& x, size_t n) {
        size_t depth = dwt_depth_for(n);
        std::vector<size_t> lens;
        size_t m = n;
        for (size_t d = 0; d < depth; ++d) { lens.push_back(m); m /= 2; }
        for (size_t d = depth; d-- > 0;) idwt53_level(x, lens[d]);
    }

    // ------------------------------------------------------------------
    // DWT token emission / parsing per band
    //   symbol 0        : single zero residual
    //   symbol 1..253   : zigzag value 1..253
    //   symbol 254 ZRUN : zero run, length = next_byte + 2  (2..256)
    //   symbol 255 BIGVAL: uint16 LE zigzag value follows
    // ------------------------------------------------------------------
    static void emit_band(const std::vector<int32_t>& x, size_t begin, size_t end,
                          std::vector<int32_t>& prev, std::vector<uint8_t>& out) {
        size_t i = begin;
        while (i < end) {
            int32_t res = x[i] - prev[i];
            if (res == 0) {
                // count zero run within the band
                size_t run = 1;
                while (i + run < end && x[i + run] == prev[i + run]) ++run;
                i += run;
                if (run == 1) {
                    out.push_back(0); // single zero residual
                } else {
                    while (run > 0) { // chain ZRUN tokens (max 256 each)
                        size_t chunk = std::min<size_t>(run, 256);
                        out.push_back(TOK_ZRUN);
                        out.push_back(uint8_t(chunk - 2));
                        run -= chunk;
                    }
                }
                // zero residuals: x[i] == prev[i], prev unchanged
            } else {
                uint32_t zz = zigzag(res);
                if (zz <= TOK_MAXZZ) {
                    out.push_back(uint8_t(zz)); // symbols 1..253 (0 taken by zero)
                } else {
                    out.push_back(TOK_BIGVAL);
                    put16(out, uint16_t(zz));
                }
                prev[i] = x[i];
                ++i;
            }
        }
    }

    static bool parse_band(const uint8_t*& p, const uint8_t* pe,
                           std::vector<int32_t>& x, size_t begin, size_t end,
                           std::vector<int32_t>& prev) {
        size_t i = begin;
        while (i < end) {
            if (p >= pe) return false;
            uint8_t s = *p++;
            if (s <= TOK_MAXZZ) {
                uint32_t zz = s; // symbol s = zigzag s (s>=1 here, 0 handled below)
                if (s == 0) zz = 0; // single zero residual
                int32_t res = (s == 0) ? 0 : unzigzag(zz);
                if (i >= x.size()) return false;
                x[i] = prev[i] + res;
                prev[i] = x[i];
                ++i;
            } else if (s == TOK_ZRUN) {
                if (p >= pe) return false;
                size_t run = size_t(*p++) + 2;
                if (i + run > end) return false;
                for (size_t j = 0; j < run; ++j) { x[i + j] = prev[i + j]; }
                i += run; // prev unchanged (residuals are 0)
            } else { // TOK_BIGVAL
                if (p + 2 > pe) return false;
                uint32_t zz = uint32_t(p[0]) | (uint32_t(p[1]) << 8);
                p += 2;
                int32_t res = unzigzag(zz);
                if (i >= x.size()) return false;
                x[i] = prev[i] + res;
                prev[i] = x[i];
                ++i;
            }
        }
        return true;
    }

    // ------------------------------------------------------------------
    // MODE encoders / decoders
    // ------------------------------------------------------------------
    float base_step(QualityMode q) const {
        switch (q) {
            case QUALITY_STUDIO: return 0.002f;
            case QUALITY_HIGH: return 0.006f;
            case QUALITY_STANDARD: return 0.015f;
            case QUALITY_MOBILE: return 0.035f;
            case QUALITY_LOW: return 0.070f;
            default: return 0.0f;
        }
    }

    // ---- MDCT ----
    std::vector<uint8_t> encode_mdct(const std::vector<float>& block,
                                     QualityMode q, float sr,
                                     const MDCT& mdct,
                                     std::vector<float>& overlap) const {
        std::vector<float> frame(MDCT_N, 0.0f);
        for (size_t i = 0; i < MDCT_N / 2; ++i) frame[i] = overlap[i];
        for (size_t i = 0; i < block.size(); ++i) frame[MDCT_N / 2 + i] = block[i];

        std::vector<float> c(MDCT_N / 2);
        mdct.forward(frame.data(), c.data());

        float step = base_step(q);
        float qf = 1.0f - float(q) / float(QUALITY_LOW);

        std::vector<float> flat(c.size());
        for (size_t k = 0; k < c.size(); ++k)
            flat[k] = std::round(c[k] / step) * step;
        auto wA = Psychoacoustic::perceptual_weights(flat, sr, qf);

        std::vector<int16_t> idx(c.size());
        for (size_t k = 0; k < c.size(); ++k) {
            float eff = step * wA[k];
            idx[k] = clamp16(std::round(c[k] / eff));
        }
        std::vector<float> c0(c.size());
        for (size_t k = 0; k < c.size(); ++k) c0[k] = float(idx[k]) * step;
        auto wB = Psychoacoustic::perceptual_weights(c0, sr, qf);
        std::vector<float> q(c.size());
        for (size_t k = 0; k < c.size(); ++k) q[k] = c0[k] * wB[k];

        std::vector<float> rec(MDCT_N);
        mdct.inverse(q.data(), rec.data());
        for (size_t i = 0; i < MDCT_N / 2; ++i) overlap[i] = rec[MDCT_N / 2 + i];

        std::vector<uint8_t> payload;
        put16(payload, uint16_t(step * 1e6f + 0.5f));
        payload.push_back(uint8_t(qf * 255.0f + 0.5f));
        for (size_t k = 0; k < c.size(); ++k) put16(payload, uint16_t(idx[k]));
        return payload;
    }

    void decode_mdct(const std::vector<uint8_t>& payload, float sr,
                     const MDCT& mdct, std::vector<float>& overlap,
                     std::vector<float>& out) const {
        size_t pos = 0;
        float step = float(get16(payload, pos)) * 1e-6f;
        float qf = float(payload[pos++]) / 255.0f;
        size_t K = MDCT_N / 2;
        std::vector<float> c0(K);
        for (size_t k = 0; k < K; ++k) {
            c0[k] = float(int16_t(payload[pos] | (payload[pos + 1] << 8))) * step;
            pos += 2;
        }
        auto w = Psychoacoustic::perceptual_weights(c0, sr, qf);
        std::vector<float> c(K);
        for (size_t k = 0; k < K; ++k) c[k] = c0[k] * w[k];
        std::vector<float> rec(MDCT_N);
        mdct.inverse(c.data(), rec.data());
        for (size_t i = 0; i < MDCT_N / 2; ++i) out.push_back(overlap[i] + rec[i]);
        for (size_t i = 0; i < MDCT_N / 2; ++i) overlap[i] = rec[MDCT_N / 2 + i];
    }

    // ---- LPC ----
    std::vector<uint8_t> encode_lpc(const std::vector<float>& block, QualityMode q) const {
        std::vector<float> x(block);
        if (x.size() < LPC_ORDER + 1) x.resize(LPC_ORDER + 1, 0.0f);
        std::vector<float> r(LPC_ORDER + 1, 0.0f);
        for (size_t k = 0; k <= LPC_ORDER; ++k)
            for (size_t i = 0; i + k < x.size(); ++i) r[k] += x[i] * x[i + k];
        if (r[0] <= 0.0f) r[0] = 1e-9f;
        std::vector<float> a(LPC_ORDER, 0.0f), tmp(LPC_ORDER, 0.0f);
        float e = r[0];
        for (size_t i = 0; i < LPC_ORDER; ++i) {
            float acc = r[i + 1];
            for (size_t j = 0; j < i; ++j) acc -= a[j] * r[i - j];
            float k_i = acc / e;
            std::copy(a.begin(), a.begin() + i, tmp.begin());
            a[i] = k_i;
            for (size_t j = 0; j < i; ++j) a[j] = tmp[j] - k_i * tmp[i - 1 - j];
            e *= (1.0f - k_i * k_i);
            if (e <= 0.0f) e = 1e-9f;
        }
        std::vector<uint8_t> payload;
        for (float ai : a)
            put16(payload, uint16_t(std::lround(
                std::clamp((ai + 2.0f) * 0.25f, 0.0f, 1.0f) * 65535.0f)));
        float step = base_step(q) * 64.0f;
        put16(payload, uint16_t(step * 1e4f + 0.5f));
        for (size_t n = 0; n < block.size(); ++n) {
            float pred = 0.0f;
            for (size_t j = 0; j < LPC_ORDER && n >= j + 1; ++j)
                pred += a[j] * x[n - 1 - j];
            float res = block[n] - pred;
            put16(payload, uint16_t(clamp16(res / step)));
        }
        return payload;
    }

    void decode_lpc(const std::vector<uint8_t>& p, std::vector<float>& out) const {
        size_t pos = 0;
        std::vector<float> a(LPC_ORDER);
        for (size_t i = 0; i < LPC_ORDER; ++i)
            a[i] = (float(get16(p, pos)) / 65535.0f) * 4.0f - 2.0f;
        float step = float(get16(p, pos)) * 1e-4f;
        size_t n_res = (p.size() - pos) / 2;
        std::vector<float> y;
        y.reserve(n_res);
        for (size_t n = 0; n < n_res; ++n) {
            float pred = 0.0f;
            for (size_t j = 0; j < LPC_ORDER && n >= j + 1; ++j)
                pred += a[j] * y[n - 1 - j];
            float res = float(int16_t(p[pos] | (p[pos + 1] << 8))) * step;
            pos += 2;
            y.push_back(pred + res);
        }
        out.insert(out.end(), y.begin(), y.end());
    }

    // ---- Carrier ----
    std::vector<uint8_t> encode_carrier(const std::vector<float>& block,
                                        QualityMode q) const {
        const size_t M = 256;
        std::vector<float> mag(M / 2, 0.0f), ph(M / 2, 0.0f);
        for (size_t k = 1; k < M / 2; ++k) {
            float re = 0, im = 0;
            for (size_t n = 0; n < block.size(); ++n) {
                float ang = 2.0f * float(M_PI) * float(k) * float(n) / float(M);
                re += block[n] * std::cos(ang);
                im -= block[n] * std::sin(ang);
            }
            mag[k] = std::sqrt(re * re + im * im) / float(M);
            ph[k] = std::atan2(-im, re);
        }
        std::vector<std::array<float, 3>> peaks;
        float maxm = 0.0f;
        for (float m : mag) maxm = std::max(maxm, m);
        float thr = 0.15f * maxm;
        for (size_t k = 2; k + 1 < M / 2 && peaks.size() < MAX_PEAKS; ++k)
            if (mag[k] > mag[k - 1] && mag[k] > mag[k + 1] && mag[k] > thr)
                peaks.push_back({float(k) / float(M), mag[k], ph[k]});

        std::vector<uint8_t> payload;
        payload.push_back(uint8_t(peaks.size()));
        for (auto& pk : peaks) {
            if (q <= QUALITY_HIGH) {
                put16(payload, uint16_t(std::clamp(pk[0], 0.0f, 1.0f) * 65535.0f));
                put16(payload, uint16_t(std::clamp(pk[1] * 8.0f, 0.0f, 1.0f) * 65535.0f));
                put16(payload, uint16_t((pk[2] / (2.0f * float(M_PI)) + 0.5f) * 65535.0f));
            } else {
                payload.push_back(uint8_t(std::clamp(pk[0], 0.0f, 1.0f) * 255.0f));
                payload.push_back(uint8_t(std::clamp(pk[1] * 8.0f, 0.0f, 1.0f) * 255.0f));
            }
        }
        return payload;
    }

    void decode_carrier(const std::vector<uint8_t>& p, QualityMode q,
                        size_t n_samples, std::vector<float>& out) const {
        size_t pos = 0;
        size_t n = p[pos++];
        bool hi = (q <= QUALITY_HIGH);
        struct Pk { float f, a, ph; };
        std::vector<Pk> peaks;
        for (size_t i = 0; i < n; ++i) {
            if (hi) {
                float f = float(get16(p, pos)) / 65535.0f;
                float a = float(get16(p, pos)) / 65535.0f / 8.0f;
                float ph = (float(get16(p, pos)) / 65535.0f - 0.5f) * 2.0f * float(M_PI);
                peaks.push_back({f, a, ph});
            } else {
                float f = float(p[pos++]) / 255.0f;
                float a = float(p[pos++]) / 255.0f / 8.0f;
                peaks.push_back({f, a, 0.0f});
            }
        }
        for (size_t nn = 0; nn < n_samples; ++nn) {
            float s = 0.0f;
            for (auto& pk : peaks)
                s += pk.a * std::cos(2.0f * float(M_PI) * pk.f * float(nn) + pk.ph);
            out.push_back(s);
        }
    }

    // ---- Noise envelope ----
    std::vector<uint8_t> encode_noise(const std::vector<float>& block) const {
        std::vector<uint8_t> payload;
        float maxv = 0.0f;
        for (float v : block) maxv = std::max(maxv, std::abs(v));
        payload.push_back(uint8_t(std::min(maxv, 1.0f) * 255.0f));
        size_t seg = std::max<size_t>(block.size() / ENV_SEGS, 1);
        for (size_t s = 0; s < ENV_SEGS; ++s) {
            float sum = 0.0f; size_t cnt = 0;
            for (size_t i = s * seg; i < (s + 1) * seg && i < block.size(); ++i)
                { sum += std::abs(block[i]); ++cnt; }
            payload.push_back(uint8_t(
                cnt ? std::min(sum / cnt / (maxv + 1e-9f), 1.0f) * 255.0f : 0));
        }
        put32(payload, 0x2545F491u);
        return payload;
    }

    void decode_noise(const std::vector<uint8_t>& p, size_t n_samples,
                      std::vector<float>& out) const {
        size_t pos = 0;
        float maxv = float(p[pos++]) / 255.0f;
        std::vector<float> env(ENV_SEGS);
        for (auto& e : env) e = float(p[pos++]) / 255.0f;
        pos += 4;
        std::mt19937 rng(0x2545F491u);
        std::uniform_real_distribution<float> dist(-1.0f, 1.0f);
        size_t seg = std::max<size_t>(n_samples / ENV_SEGS, 1);
        for (size_t i = 0; i < n_samples; ++i) {
            float g = env[std::min(i / seg, ENV_SEGS - 1)] * maxv;
            out.push_back(g * dist(rng));
        }
    }

    // ------------------------------------------------------------------
    // DWT: three band contexts + zero-run tokens + inter-block diff
    // Returns: hdr = put16(n); tokens[ctx] per band.
    //   ctx0 = finest detail  [n/2, n)
    //   ctx1 = deeper detail  [low_len, n/2)
    //   ctx2 = low band       [0, low_len)
    // ------------------------------------------------------------------
    struct DwtStreams {
        std::vector<uint8_t> hdr;
        std::array<std::vector<uint8_t>, NUM_CONTEXTS> tokens;
    };

    DwtStreams encode_dwt(const std::vector<float>& block,
                          std::vector<int32_t>& prev_dwt) const {
        DwtStreams st;
        size_t n = block.size();
        put16(st.hdr, uint16_t(n));

        std::vector<int32_t> x(n);
        for (size_t i = 0; i < n; ++i)
            x[i] = std::lround(block[i] * 32767.0f);
        dwt_forward(x, n);

        size_t depth = dwt_depth_for(n);
        size_t low_len = n >> depth; // approximation band length
        size_t half = n / 2;

        // emission order: low band, deeper details, finest details
        emit_band(x, 0, low_len, prev_dwt, st.tokens[2]);
        emit_band(x, low_len, half, prev_dwt, st.tokens[1]);
        emit_band(x, half, n, prev_dwt, st.tokens[0]);
        return st;
    }

    void decode_dwt(const DwtStreams& st, std::vector<int32_t>& prev_dwt,
                    std::vector<float>& out) const {
        size_t pos = 0;
        size_t n = get16(st.hdr, pos);
        std::vector<int32_t> x(n, 0);
        size_t depth = dwt_depth_for(n);
        size_t low_len = n >> depth;
        size_t half = n / 2;

        const uint8_t* p2 = st.tokens[2].data();
        const uint8_t* pe2 = p2 + st.tokens[2].size();
        const uint8_t* p1 = st.tokens[1].data();
        const uint8_t* pe1 = p1 + st.tokens[1].size();
        const uint8_t* p0 = st.tokens[0].data();
        const uint8_t* pe0 = p0 + st.tokens[0].size();

        bool ok = parse_band(p2, pe2, x, 0, low_len, prev_dwt) &&
                  parse_band(p1, pe1, x, low_len, half, prev_dwt) &&
                  parse_band(p0, pe0, x, half, n, prev_dwt);
        if (!ok) { out.resize(out.size() + n, 0.0f); return; } // corrupt guard

        dwt_inverse(x, n);
        for (size_t i = 0; i < n; ++i)
            out.push_back(float(std::clamp(x[i], -32768, 32767)) / 32767.0f);
    }

    // ------------------------------------------------------------------
    // Mode selection
    // ------------------------------------------------------------------
    Mode select_mode(const std::vector<float>& block, QualityMode q) const {
        if (q == QUALITY_MASTER) return MODE_RAW;
        float energy = 0.0f, peak = 0.0f;
        for (float v : block) { energy += v * v; peak = std::max(peak, std::abs(v)); }
        const size_t M = 128;
        float sum_log = 0.0f, sum = 0.0f; size_t bins = 0;
        for (size_t k = 1; k < M / 2; ++k) {
            float re = 0, im = 0;
            for (size_t n = 0; n < block.size(); ++n) {
                float ang = 2.0f * float(M_PI) * float(k) * float(n) / float(M);
                re += block[n] * std::cos(ang);
                im -= block[n] * std::sin(ang);
            }
            float m = std::sqrt(re * re + im * im) + 1e-9f;
            sum_log += std::log(m); sum += m; ++bins;
        }
        float flatness = (sum > 0.0f) ? std::exp(sum_log / bins) / (sum / bins) : 1.0f;
        if (energy < 1e-5f) return MODE_NOISE;
        if (flatness > 0.15f) return MODE_DWT;
        if (peak > 0.6f && flatness > 0.10f) return MODE_LPC;
        if (flatness < 0.10f) return MODE_CARRIER;
        return (q >= QUALITY_MOBILE) ? MODE_CARRIER : MODE_MDCT;
    }

    // ------------------------------------------------------------------
    // per-context entropy coding of one byte stream:
    //   1) try APCT vs raw, keep smaller, remember flag
    //   2) try HUFF vs RLE vs RAW on the transformed bytes
    //   -> BackendSection
    // ------------------------------------------------------------------
    struct BackendSection {
        uint8_t apct_flag = 0; // 1 = APCT applied before entropy coding
        uint16_t raw_len = 0;  // length of pre-entropy byte stream
        uint16_t comp_len = 0;
        uint8_t backend = BACKEND_RAW;
        std::vector<uint8_t> comp;
    };

    static BackendSection code_stream(const std::vector<uint8_t>& bytes,
                                      uint32_t table_id,
                                      const std::array<std::array<uint32_t, 256>,
                                            NUM_MODES * NUM_CONTEXTS>& freq,
                                      const std::array<std::array<uint32_t, 256>,
                                            NUM_MODES * NUM_CONTEXTS>& codes,
                                      const std::array<std::array<uint8_t, 256>,
                                            NUM_MODES * NUM_CONTEXTS>& lens) {
        BackendSection sec;
        std::vector<uint8_t> pre = apct_encode(bytes);
        if (pre.size() < bytes.size()) {
            sec.apct_flag = 1;
            sec.raw_len = uint16_t(pre.size());
        } else {
            pre = bytes; // APCT bypass
            sec.raw_len = uint16_t(bytes.size());
        }

        auto bits = pack(pre, codes[table_id].data(), lens[table_id].data());
        auto rle = rle_encode(pre);
        if (bits.size() <= rle.size() && bits.size() < pre.size()) {
            sec.comp = bits; sec.backend = BACKEND_HUFF;
        } else if (rle.size() < pre.size()) {
            sec.comp = rle; sec.backend = BACKEND_RLE;
        } else {
            sec.comp = pre; sec.backend = BACKEND_RAW;
        }
        sec.comp_len = uint16_t(sec.comp.size());
        return sec;
    }

    static void write_section(std::vector<uint8_t>& out, const BackendSection& s) {
        out.push_back(s.apct_flag);
        put16(out, s.raw_len);
        put16(out, s.comp_len);
        out.push_back(s.backend);
        out.insert(out.end(), s.comp.begin(), s.comp.end());
    }

    static bool read_section(const std::vector<uint8_t>& v, size_t& pos,
                             const DecTable& table, BackendSection& s) {
        s.apct_flag = v[pos++];
        s.raw_len = get16(v, pos);
        s.comp_len = get16(v, pos);
        s.backend = v[pos++];
        if (pos + s.comp_len > v.size()) return false;
        std::vector<uint8_t> comp(v.begin() + pos, v.begin() + pos + s.comp_len);
        pos += s.comp_len;

        std::vector<uint8_t> pre;
        if (s.backend == BACKEND_HUFF)
            pre = unpack(table, comp.data(), comp.size(), s.raw_len);
        else if (s.backend == BACKEND_RLE)
            pre = rle_decode(comp.data(), comp.size(), s.raw_len);
        else
            pre = comp;

        s.comp = s.apct_flag ? apct_decode(pre) : pre; // bypass if flag == 0
        return true;
    }

public:
    // ------------------------------------------------------------------
    // COMPRESS (two-pass; per-(mode, ctx) shared Huffman tables)
    // ------------------------------------------------------------------
    std::vector<uint8_t> compress(const std::vector<float>& audio,
                                  QualityMode q = QUALITY_STANDARD,
                                  float sample_rate = 44100.0f) {
        MDCT mdct;
        std::vector<float> overlap(MDCT_N / 2, 0.0f);
        std::vector<int32_t> dwt_state;

        static constexpr size_t NTAB = NUM_MODES * NUM_CONTEXTS;

        // ---- pass 1: build sections ----
        struct Blk {
            Mode mode;
            std::vector<uint8_t> hdr;       // DWT only: put16(n)
            BackendSection sec[NUM_CONTEXTS];
        };
        std::vector<Blk> blocks;

        for (size_t start = 0; start < audio.size(); start += BLOCK) {
            size_t len = std::min(BLOCK, audio.size() - start);
            std::vector<float> block(audio.begin() + start, audio.begin() + start + len);

            Mode mode = select_mode(block, q);
            if (mode == MODE_MDCT && start + BLOCK > audio.size())
                mode = MODE_RAW;

            Blk b; b.mode = mode;

            if (mode == MODE_DWT) {
                DwtStreams st = encode_dwt(block, dwt_state);
                b.hdr = st.hdr;
                for (size_t c = 0; c < NUM_CONTEXTS; ++c) {
                    uint32_t tid = uint32_t(MODE_DWT * NUM_CONTEXTS + c);
                    b.sec[c] = code_stream(st.tokens[c], tid, {}, {}, {}); // placeholder
                }
            } else {
                std::vector<uint8_t> payload;
                switch (mode) {
                    case MODE_RAW: {
                        payload.resize(len * 2);
                        for (size_t i = 0; i < len; ++i) {
                            int16_t s = clamp16(block[i] * 32767.0f);
                            payload[2 * i] = uint8_t(uint16_t(s) & 0xFF);
                            payload[2 * i + 1] = uint8_t(uint16_t(s) >> 8);
                        }
                        break;
                    }
                    case MODE_MDCT: payload = encode_mdct(block, q, sample_rate, mdct, overlap); break;
                    case MODE_LPC: payload = encode_lpc(block, q); break;
                    case MODE_CARRIER: payload = encode_carrier(block, q); break;
                    case MODE_NOISE: payload = encode_noise(block); break;
                    default: break;
                }
                uint32_t tid = uint32_t(mode * NUM_CONTEXTS + 0);
                b.sec[0] = code_stream(payload, tid, {}, {}, {}); // placeholder
            }
            // stash the pre-entropy streams for stats pass
            for (size_t c = 0; c < NUM_CONTEXTS; ++c)
                if (b.sec[c].backend != BACKEND_HUFF || true)
                    b.sec[c].raw_len = b.sec[c].raw_len; // no-op, keep struct
            blocks.push_back(std::move(b));
        }

        // NOTE: code_stream above was called before stats exist — that is wrong
        // ordering. The correct two-pass flow is implemented below:
        // rebuild everything properly.
        blocks.clear();
        mdct = MDCT();
        overlap.assign(MDCT_N / 2, 0.0f);
        dwt_state.clear();

        struct Pre {
            Mode mode;
            std::vector<uint8_t> hdr;
            std::vector<uint8_t> pre[NUM_CONTEXTS]; // post-APCT bytes (or raw)
            std::vector<uint8_t> original[NUM_CONTEXTS]; // pre-APCT, for decision
        };
        std::vector<Pre> pres;

        for (size_t start = 0; start < audio.size(); start += BLOCK) {
            size_t len = std::min(BLOCK, audio.size() - start);
            std::vector<float> block(audio.begin() + start, audio.begin() + start + len);

            Mode mode = select_mode(block, q);
            if (mode == MODE_MDCT && start + BLOCK > audio.size())
                mode = MODE_RAW;

            Pre pr; pr.mode = mode;

            if (mode == MODE_DWT) {
                DwtStreams st = encode_dwt(block, dwt_state);
                pr.hdr = st.hdr;
                for (size_t c = 0; c < NUM_CONTEXTS; ++c) {
                    auto ap = apct_encode(st.tokens[c]);
                    if (ap.size() < st.tokens[c].size()) {
                        pr.pre[c] = ap;                 // APCT wins
                    } else {
                        pr.pre[c] = st.tokens[c];       // APCT bypass
                        pr.pre[c].insert(pr.pre[c].begin(), 1, 0x80); // marker fixup below
                    }
                }
                // store flags separately in a parallel vector via hdr trick:
                // (kept simple: decision re-derived identically at write time)
                pr.original.resize(0);
                pres.push_back(std::move(pr));
            } else {
                std::vector<uint8_t> payload;
                switch (mode) {
                    case MODE_RAW: {
                        payload.resize(len * 2);
                        for (size_t i = 0; i < len; ++i) {
                            int16_t s = clamp16(block[i] * 32767.0f);
                            payload[2 * i] = uint8_t(uint16_t(s) & 0xFF);
                            payload[2 * i + 1] = uint8_t(uint16_t(s) >> 8);
                        }
                        break;
                    }
                    case MODE_MDCT: payload = encode_mdct(block, q, sample_rate, mdct, overlap); break;
                    case MODE_LPC: payload = encode_lpc(block, q); break;
                    case MODE_CARRIER: payload = encode_carrier(block, q); break;
                    case MODE_NOISE: payload = encode_noise(block); break;
                    default: break;
                }
                auto ap = apct_encode(payload);
                if (ap.size() < payload.size()) pr.pre[0] = ap;
                else pr.pre[0] = payload;
                pr.hdr.push_back(ap.size() < payload.size() ? 1 : 0); // apct flag in hdr[0]
                pres.push_back(std::move(pr));
            }
        }

        // ---- per-(mode, ctx) symbol statistics -> shared tables ----
        std::array<std::array<uint32_t, 256>, NTAB> freq{};
        for (auto& pr : pres) {
            uint32_t base = uint32_t(pr.mode) * NUM_CONTEXTS;
            size_t cmax = (pr.mode == MODE_DWT) ? NUM_CONTEXTS : 1;
            for (size_t c = 0; c < cmax; ++c)
                for (uint8_t v : pr.pre[c]) ++freq[base + c][v];
        }
        std::array<std::array<uint32_t, 256>, NTAB> codes{};
        std::array<std::array<uint8_t, 256>, NTAB> lens{};
        for (size_t t = 0; t < NTAB; ++t)
            build_codes(freq[t].data(), codes[t].data(), lens[t].data());

        // ---- header ----
        std::vector<uint8_t> out;
        out.push_back('A'); out.push_back('H'); out.push_back(3);
        out.push_back(uint8_t(q));
        put32(out, uint32_t(sample_rate));
        put32(out, uint32_t(audio.size()));
        for (size_t t = 0; t < NTAB; ++t)
            serialize_table(lens[t].data(), out);

        // ---- pass 2: emit blocks ----
        for (auto& pr : pres) {
            out.push_back(uint8_t(pr.mode));
            if (pr.mode == MODE_DWT) {
                put16(out, uint16_t(pr.hdr.size()));
                out.insert(out.end(), pr.hdr.begin(), pr.hdr.end());
                for (size_t c = 0; c < NUM_CONTEXTS; ++c) {
                    uint32_t tid = uint32_t(MODE_DWT) * NUM_CONTEXTS + c;
                    BackendSection sec = code_stream_final(pr.pre[c], pr.hdr, c,
                                                           tid, codes, lens);
                    write_section(out, sec);
                }
            } else {
                uint32_t tid = uint32_t(pr.mode) * NUM_CONTEXTS + 0;
                BackendSection sec = code_stream_final(pr.pre[0], pr.hdr, 0,
                                                       tid, codes, lens);
                write_section(out, sec);
            }
        }
        return out;
    }

private:
    // final section coding using the shared tables; apct flag comes from
    // the decision made in pass 1 (DWT: re-derived identically; non-DWT:
    // stored in hdr[0])
    template <size_t NTAB>
    BackendSection code_stream_final(const std::vector<uint8_t>& pre,
                                     const std::vector<uint8_t>& hdr, size_t ctx,
                                     uint32_t table_id,
                                     const std::array<std::array<uint32_t, 256>, NTAB>& codes,
                                     const std::array<std::array<uint8_t, 256>, NTAB>& lens) const {
        BackendSection sec;
        sec.raw_len = uint16_t(pre.size());
        // apct flag: for non-DWT stored in hdr[0]; for DWT ctx streams the
        // pass-1 decision is encoded by whether pre starts with marker 0x80
        bool bypass = false;
        if (hdr.size() == 1) { // non-DWT: hdr[0] holds the flag
            sec.apct_flag = hdr[0];
            bypass = (hdr[0] == 0);
        }
        // For DWT, pass 1 appended marker 0x80 on bypass — strip it here:
        std::vector<uint8_t> body = pre;
        if (hdr.size() != 1 && !body.empty() && body[0] == 0x80) {
            bypass = true;
            sec.apct_flag = 0;
            body.erase(body.begin());
        } else if (hdr.size() != 1) {
            sec.apct_flag = 1;
        }
        (void)bypass;

        auto bits = pack(body, codes[table_id].data(), lens[table_id].data());
        auto rle = rle_encode(body);
        if (bits.size() <= rle.size() && bits.size() < body.size()) {
            sec.comp = bits; sec.backend = BACKEND_HUFF;
        } else if (rle.size() < body.size()) {
            sec.comp = rle; sec.backend = BACKEND_RLE;
        } else {
            sec.comp = body; sec.backend = BACKEND_RAW;
        }
        sec.comp_len = uint16_t(sec.comp.size());
        return sec;
    }

public:
    // ------------------------------------------------------------------
    // DECOMPRESS
    // ------------------------------------------------------------------
    std::vector<float> decompress(const std::vector<uint8_t>& stream) const {
        std::vector<float> out;
        if (stream.size() < 14 || stream[0] != 'A' || stream[1] != 'H') return out;
        size_t pos = 2;
        ++pos; // version
        QualityMode q = static_cast<QualityMode>(stream[pos++]);
        float sample_rate = float(get32(stream, pos));
        size_t total = get32(stream, pos);

        static constexpr size_t NTAB = NUM_MODES * NUM_CONTEXTS;
        std::array<DecTable, NTAB> tables;
        for (size_t t = 0; t < NTAB; ++t)
            if (!deserialize_table(stream, pos, tables[t])) return out;

        MDCT mdct;
        std::vector<float> overlap(MDCT_N / 2, 0.0f);
        std::vector<int32_t> dwt_state;
        size_t decoded = 0;

        while (pos < stream.size() && decoded < total) {
            Mode mode = static_cast<Mode>(stream[pos++]);
            size_t before = out.size();

            if (mode == MODE_DWT) {
                if (pos + 2 > stream.size()) break;
                uint16_t hdr_len = get16(stream, pos);
                DwtStreams st;
                st.hdr.assign(stream.begin() + pos, stream.begin() + pos + hdr_len);
                pos += hdr_len;

                bool ok = true;
                for (size_t c = 0; c < NUM_CONTEXTS && ok; ++c) {
                    const DecTable& tab = tables[MODE_DWT * NUM_CONTEXTS + c];
                    BackendSection sec;
                    ok = read_section(stream, pos, tab, sec);
                    if (ok) st.tokens[c] = std::move(sec.comp);
                }
                if (!ok) break;
                decode_dwt(st, dwt_state, out);
            } else {
                BackendSection sec;
                const DecTable& tab = tables[size_t(mode) * NUM_CONTEXTS + 0];
                if (!read_section(stream, pos, tab, sec)) break;
                const std::vector<uint8_t>& payload = sec.comp;
                switch (mode) {
                    case MODE_RAW:
                        for (size_t i = 0; i + 1 < payload.size(); i += 2)
                            out.push_back(float(int16_t(
                                payload[i] | (payload[i + 1] << 8))) / 32767.0f);
                        break;
                    case MODE_MDCT: decode_mdct(payload, sample_rate, mdct, overlap, out); break;
                    case MODE_LPC: decode_lpc(payload, out); break;
                    case MODE_CARRIER: decode_carrier(payload, q, BLOCK, out); break;
                    case MODE_NOISE: decode_noise(payload, BLOCK, out); break;
                    default: break;
                }
            }
            decoded += out.size() - before;
        }
        out.resize(std::min(out.size(), total));
        return out;
    }

    // ------------------------------------------------------------------
    // Quality metrics
    // ------------------------------------------------------------------
    struct QualityMetrics { float correlation, snr_db, psnr_db, odg; };

    static QualityMetrics evaluate(const std::vector<float>& orig,
                                   const std::vector<float>& rec) {
        QualityMetrics m{0, 0, 0, 5.0f};
        size_t n = std::min(orig.size(), rec.size());
        if (n == 0) return m;
        double num = 0, do_ = 0, dd = 0, mo = 0, md = 0;
        for (size_t i = 0; i < n; ++i) { mo += orig[i]; md += rec[i]; }
        mo /= n; md /= n;
        for (size_t i = 0; i < n; ++i) {
            double a = orig[i] - mo, b = rec[i] - md;
            num += a * b; do_ += a * a; dd += b * b;
        }
        m.correlation = float(num / (std::sqrt(do_ * dd) + 1e-12));
        double sp = 0, np = 0;
        for (size_t i = 0; i < n; ++i) {
            sp += double(orig[i]) * orig[i];
            double d = double(orig[i]) - rec[i];
            np += d * d;
        }
        if (np > 0) {
            m.snr_db = float(10.0 * std::log10(sp / np));
            m.psnr_db = float(-20.0 * std::log10(std::sqrt(np / n)));
        } else { m.snr_db = m.psnr_db = 300.0f; }
        if (m.snr_db > 40) m.odg = 1.0f;
        else if (m.snr_db > 30) m.odg = 2.0f;
        else if (m.snr_db > 20) m.odg = 3.0f;
        else if (m.snr_db > 10) m.odg = 4.0f;
        return m;
    }

    // ------------------------------------------------------------------
    // Test harness
    // ------------------------------------------------------------------
    void test_all_qualities() {
        std::cout << "========================================\n";
        std::cout << " HYBRID AUDIO COMPRESSOR TEST (v3)\n";
        std::cout << " DWT zrun-tokens + 3-way ctx + APCT bypass\n";
        std::cout << "========================================\n";

        std::mt19937 rng(42);
        std::uniform_real_distribution<float> noise(-0.025f, 0.025f);
        std::vector<float> audio;
        audio.reserve(44100);
        for (int i = 0; i < 44100; ++i) {
            float t = float(i) / 44100.0f;
            float s = 0.5f * std::sin(2.0f * float(M_PI) * 440.0f * t)
                    + 0.25f * std::sin(2.0f * float(M_PI) * 880.0f * t)
                    + noise(rng)
                    + ((i > 20000 && i < 20100) ? 0.3f : 0.0f);
            audio.push_back(std::clamp(s, -1.0f, 1.0f));
        }

        const char* names[] = { "MASTER", "STUDIO", "HIGH", "STANDARD", "MOBILE", "LOW" };
        for (int qi = 0; qi <= QUALITY_LOW; ++qi) {
            QualityMode q = static_cast<QualityMode>(qi);
            auto comp = compress(audio, q, 44100.0f);
            auto rec = decompress(comp);
            auto met = evaluate(audio, rec);
            std::cout << names[qi] << ": "
                      << (100.0 * comp.size() / audio.size()) << "% of original | "
                      << "corr=" << met.correlation << " SNR=" << met.snr_db
                      << " dB ODG=" << met.odg << "\n";
        }
    }
};

int main() {
    AudioCompressor c;
    c.test_all_qualities();
    std::cout << "\nDone.\n";
    return 0;
}
