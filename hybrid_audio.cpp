// ============================================================================
// hybrid_audio_compressor.cpp  —  full source dump
// C++17, single file. Build:  g++ -std=c++17 -O2 hybrid_audio_compressor.cpp
//
// Stream format (version 2):
//   magic 'AH', version, quality, sample_rate(f32 bits), total_samples
//   6 per-mode shared Huffman tables (one per Mode enum value)
//   per block: mode, payload_size, comp_size, backend, entropy-coded bits
//
// Modes:
//   0 RAW      lossless int16 PCM
//   1 MDCT     1024-point MDCT + psychoacoustic scalar quantization (TDAC)
//   2 LPC      12th-order Levinson-Durbin + quantized residual
//   3 CARRIER  small real-DFT peak set (sinusoidal model)
//   4 NOISE    temporal envelope + deterministic PRNG noise
//   5 DWT      LeGall 5/3 integer lifting + inter-block coefficient
//              prediction (stores ONLY differences; reversible => lossless)
//
// Entropy backends per block: 0 RAW, 1 RLE, 2 HUFF (shared per-mode table)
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
    static constexpr size_t BLOCK = 512;   // hop / samples per block
    static constexpr size_t MDCT_N = 1024; // window length (N/2 coeffs)
    static constexpr size_t MAX_PEAKS = 8;
    static constexpr size_t LPC_ORDER = 12;
    static constexpr size_t ENV_SEGS = 16;
    static constexpr size_t DWT_MIN_LEN = 16; // min band length to recurse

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

    // ==================================================================
    // HUFFMAN (canonical, two-pass static; shared per-mode tables)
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
        // canonical decode accelerators
        uint32_t first_code[33] = {0};
        uint32_t count[33] = {0};
        uint32_t offset[33] = {0}; // index into sym_sorted
        uint8_t sym_sorted[256];
    };

    // Build code lengths from frequencies (heap-based Huffman tree),
    // then assign canonical codes.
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
        // canonical assignment: sort by (len, sym)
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

    // serialize table: put16(nsym), then (sym byte + put16(len)) per symbol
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
        // sort indices by (len, sym)
        std::vector<uint32_t> order(t.nsym);
        for (uint32_t i = 0; i < t.nsym; ++i) order[i] = i;
        std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
            return t.len[a] != t.len[b] ? t.len[a] < t.len[b] : t.sym[a] < t.sym[b]; });
        for (uint32_t l = 1; l <= 32; ++l) { t.count[l] = 0; t.first_code[l] = 0; }
        for (uint32_t i = 0; i < t.nsym; ++i) ++t.count[t.len[i]];
        // first canonical code per length
        uint32_t code = 0;
        for (uint32_t l = 1; l <= 32; ++l) {
            t.first_code[l] = code;
            code = (code + t.count[l]) << 1;
        }
        // offsets + sorted symbols
        uint32_t acc = 0;
        for (uint32_t l = 1; l <= 32; ++l) { t.offset[l] = acc; acc += t.count[l]; }
        for (uint32_t i = 0; i < t.nsym; ++i)
            t.sym_sorted[t.offset[t.len[i]] + (i - t.offset[t.len[i]])] = t.sym[i];
        // recompute sym_sorted properly: place in (len,sym) order
        {
            uint32_t idx[33];
            for (uint32_t l = 1; l <= 32; ++l) idx[l] = t.offset[l];
            for (uint32_t i = 0; i < t.nsym; ++i) {
                uint32_t l = t.len[order[i]];
                t.sym_sorted[idx[l]++] = t.sym[order[i]];
            }
        }
        return true;
    }

    // pack data with canonical codes, MSB-first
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
                if (cl > 32) { cur = 0; cl = 0; continue; } // corrupt stream guard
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
    // RLE (escape-free, control-byte format)
    //   c <= 127 : copy next c literals
    //   c >= 128 : repeat next byte (c - 126) times (2..129)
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
    // APCT-style reversible byte transform (fold + XOR-delta), mod 256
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
    // PSYCHOACOUSTIC MODEL (Bark spreading + Terhardt absolute threshold)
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
    // MDCT (correct kernel, sine window; caller handles TDAC overlap-add)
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
    // One level over x[0..n): evens x[0..half), odds x[half..n)
    // ==================================================================
    static void dwt53_level(std::vector<int32_t>& x, size_t n) {
        size_t half = n / 2;
        // predict (high-pass)
        for (size_t i = 0; i + 1 < half; ++i)
            x[half + i] -= (x[i] + x[i + 1]) >> 1;
        x[n - 1] -= x[half - 1];
        // update (low-pass)
        for (size_t i = 0; i + 1 < half; ++i)
            x[i] += (x[half + i] + x[half + i + 1] + 2) >> 2;
        x[half - 1] += (x[half] + 2) >> 2;
    }
    static void idwt53_level(std::vector<int32_t>& x, size_t n) {
        size_t half = n / 2;
        // undo update
        for (size_t i = 0; i + 1 < half; ++i)
            x[i] -= (x[half + i] + x[half + i + 1] + 2) >> 2;
        x[half - 1] -= (x[half] + 2) >> 2;
        // undo predict
        for (size_t i = 0; i + 1 < half; ++i)
            x[half + i] += (x[i] + x[i + 1]) >> 1;
        x[n - 1] += x[half - 1];
    }
    // deterministic adaptive depth from n (both sides re-derive it)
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
        // replay level lengths in reverse
        std::vector<size_t> lens;
        size_t m = n;
        for (size_t d = 0; d < depth; ++d) { lens.push_back(m); m /= 2; }
        for (size_t d = depth; d-- > 0;) idwt53_level(x, lens[d]);
    }

    // ------------------------------------------------------------------
    // MODE encoders / decoders
    // ------------------------------------------------------------------
    float base_step(QualityMode q) const {
        switch (q) {
            case QUALITY_STUDIO:   return 0.002f;
            case QUALITY_HIGH:     return 0.006f;
            case QUALITY_STANDARD: return 0.015f;
            case QUALITY_MOBILE:   return 0.035f;
            case QUALITY_LOW:      return 0.070f;
            default:               return 0.0f;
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

        // pass A: flat quantization -> weights
        std::vector<float> flat(c.size());
        for (size_t k = 0; k < c.size(); ++k)
            flat[k] = std::round(c[k] / step) * step;
        auto wA = Psychoacoustic::perceptual_weights(flat, sr, qf);

        // weighted indices (stored)
        std::vector<int16_t> idx(c.size());
        for (size_t k = 0; k < c.size(); ++k) {
            float eff = step * wA[k];
            idx[k] = clamp16(std::round(c[k] / eff));
        }
        // decoder-consistent dequantization for overlap feed:
        //   q[k] = idx[k]*step * weights(idx[k]*step)[k]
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
        for (size_t k = 0; k < K; ++k)
            c0[k] = float(int16_t(payload[pos] | (payload[pos + 1] << 8))) * step,
            pos += 2;
        auto w = Psychoacoustic::perceptual_weights(c0, sr, qf);
        std::vector<float> c(K);
        for (size_t k = 0; k < K; ++k) c[k] = c0[k] * w[k]; // same as encoder feed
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

    // ---- Carrier (sinusoidal model) ----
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
        std::vector<std::array<float, 3>> peaks; // freq, amp, phase
        float maxm = 0.0f;
        for (float m : mag) maxm = std::max(maxm, m);
        float thr = 0.15f * maxm;
        for (size_t k = 2; k + 1 < M / 2 && peaks.size() < MAX_PEAKS; ++k)
            if (mag[k] > mag[k - 1] && mag[k] > mag[k + 1] && mag[k] > thr)
                peaks.push_back({float(k) / float(M), mag[k], ph[k]});

        std::vector<uint8_t> payload;
        payload.push_back(uint8_t(peaks.size()));
        for (auto& pk : peaks) {
            if (q <= QUALITY_HIGH) { // 16-bit triple
                put16(payload, uint16_t(std::clamp(pk[0], 0.0f, 1.0f) * 65535.0f));
                put16(payload, uint16_t(std::clamp(pk[1] * 8.0f, 0.0f, 1.0f) * 65535.0f));
                put16(payload, uint16_t((pk[2] / (2.0f * float(M_PI)) + 0.5f) * 65535.0f));
            } else { // 8-bit pair (phase dropped)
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
        put32(payload, 0x2545F491u); // fixed deterministic seed
        return payload;
    }

    void decode_noise(const std::vector<uint8_t>& p, size_t n_samples,
                      std::vector<float>& out) const {
        size_t pos = 0;
        float maxv = float(p[pos++]) / 255.0f;
        std::vector<float> env(ENV_SEGS);
        for (auto& e : env) e = float(p[pos++]) / 255.0f;
        pos += 4; // seed (fixed, decoder-owned)
        std::mt19937 rng(0x2545F491u);
        std::uniform_real_distribution<float> dist(-1.0f, 1.0f);
        size_t seg = std::max<size_t>(n_samples / ENV_SEGS, 1);
        for (size_t i = 0; i < n_samples; ++i) {
            float g = env[std::min(i / seg, ENV_SEGS - 1)] * maxv;
            out.push_back(g * dist(rng));
        }
    }

    // ---- DWT: store ONLY differences from the previous block's DWT ----
    std::vector<uint8_t> encode_dwt(const std::vector<float>& block,
                                    std::vector<int32_t>& prev_dwt) const {
        std::vector<int32_t> x(block.size());
        for (size_t i = 0; i < block.size(); ++i)
            x[i] = std::lround(block[i] * 32767.0f);
        dwt_forward(x, x.size());

        std::vector<uint8_t> payload;
        put16(payload, uint16_t(x.size()));
        for (size_t i = 0; i < x.size(); ++i) {
            int32_t pred = (i < prev_dwt.size()) ? prev_dwt[i] : 0;
            int32_t res = x[i] - pred;             // ONLY the difference stored
            uint32_t zz = uint32_t((res << 1) ^ (res >> 31)); // zigzag map
            while (zz >= 0x80) {
                payload.push_back(uint8_t(0x80 | (zz & 0x7F)));
                zz >>= 7;
            }
            payload.push_back(uint8_t(zz));
            prev_dwt[i] = x[i];                    // update predictor state
        }
        return payload;
    }

    void decode_dwt(const std::vector<uint8_t>& p, size_t pos,
                    std::vector<int32_t>& prev_dwt, std::vector<float>& out) const {
        size_t n = get16(p, pos);
        std::vector<int32_t> x(n);
        for (size_t i = 0; i < n; ++i) {
            uint32_t zz = 0; int shift = 0; uint8_t b;
            do { b = p[pos++]; zz |= uint32_t(b & 0x7F) << shift; shift += 7; }
            while (b & 0x80);
            int32_t res = int32_t((zz >> 1) ^ (~(zz & 1) + 1)); // un-zigzag
            int32_t pred = (i < prev_dwt.size()) ? prev_dwt[i] : 0;
            x[i] = pred + res;
            prev_dwt[i] = x[i];
        }
        dwt_inverse(x, n);
        for (size_t i = 0; i < n; ++i)
            out.push_back(float(std::clamp(x[i], -32768, 32767)) / 32767.0f);
    }

    // ------------------------------------------------------------------
    // Mode selection
    // ------------------------------------------------------------------
    Mode select_mode(const std::vector<float>& block, QualityMode q) const {
        if (q == QUALITY_MASTER) return MODE_RAW; // lossless guarantee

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
        // transient / broadband-ish content -> DWT (compact support, no pre-echo,
        // and inter-block prediction residuals are tiny on steady regions)
        if (flatness > 0.15f && energy >= 1e-5f) return MODE_DWT;
        if (peak > 0.6f && flatness > 0.10f) return MODE_LPC;
        if (flatness < 0.10f) return MODE_CARRIER;
        return (q >= QUALITY_MOBILE) ? MODE_CARRIER : MODE_MDCT;
    }

public:
    // ------------------------------------------------------------------
    // COMPRESS (two-pass: pass 1 builds payloads + per-mode statistics,
    // pass 2 entropy-codes every block with ONE shared table per mode)
    // ------------------------------------------------------------------
    std::vector<uint8_t> compress(const std::vector<float>& audio,
                                  QualityMode q = QUALITY_STANDARD,
                                  float sample_rate = 44100.0f) {
        MDCT mdct;
        std::vector<float> overlap(MDCT_N / 2, 0.0f);
        std::vector<int32_t> dwt_state;

        // ---- pass 1: payloads + APCT per block ----
        struct Blk { Mode mode; std::vector<uint8_t> apct; };
        std::vector<Blk> blocks;

        for (size_t start = 0; start < audio.size(); start += BLOCK) {
            size_t len = std::min(BLOCK, audio.size() - start);
            std::vector<float> block(audio.begin() + start, audio.begin() + start + len);

            Mode mode = select_mode(block, q);
            if (mode == MODE_MDCT && start + BLOCK > audio.size())
                mode = MODE_RAW; // avoid TDAC edge on final short block

            std::vector<uint8_t> payload;
            switch (mode) {
                case MODE_RAW: {
                    payload.resize(len * 2);
                    for (size_t i = 0; i < len; ++i) {
                        int16_t s = clamp16(block[i] * 32767.0f);
                        payload[2 * i]     = uint8_t(uint16_t(s) & 0xFF);
                        payload[2 * i + 1] = uint8_t(uint16_t(s) >> 8);
                    }
                    break;
                }
                case MODE_MDCT:    payload = encode_mdct(block, q, sample_rate, mdct, overlap); break;
                case MODE_LPC:     payload = encode_lpc(block, q); break;
                case MODE_CARRIER: payload = encode_carrier(block, q); break;
                case MODE_NOISE:   payload = encode_noise(block); break;
                case MODE_DWT:     payload = encode_dwt(block, dwt_state); break;
            }
            blocks.push_back({mode, apct_encode(payload)});
        }

        // ---- per-mode symbol statistics -> shared tables ----
        static uint32_t freq[NUM_MODES][256] = {};
        for (int m = 0; m < NUM_MODES; ++m)
            for (int s = 0; s < 256; ++s) freq[m][s] = 0;
        for (auto& b : blocks) for (uint8_t v : b.apct) ++freq[b.mode][v];

        std::array<std::array<uint32_t, 256>, NUM_MODES> codes{};
        std::array<std::array<uint8_t, 256>, NUM_MODES> lens{};
        for (int m = 0; m < NUM_MODES; ++m)
            build_codes(freq[m], codes[m].data(), lens[m].data());

        // ---- header ----
        std::vector<uint8_t> out;
        out.push_back('A'); out.push_back('H'); out.push_back(2);
        out.push_back(uint8_t(q));
        put32(out, uint32_t(sample_rate));
        put32(out, uint32_t(audio.size()));
        for (int m = 0; m < NUM_MODES; ++m)
            serialize_table(lens[m].data(), out); // one shared table per mode

        // ---- pass 2: blocks ----
        for (auto& b : blocks) {
            std::vector<uint8_t> comp;
            uint8_t backend;
            auto bits = pack(b.apct, codes[b.mode].data(), lens[b.mode].data());
            auto rle  = rle_encode(b.apct);
            if (bits.size() <= rle.size() && bits.size() < b.apct.size()) {
                comp = bits; backend = BACKEND_HUFF;
            } else if (rle.size() < b.apct.size()) {
                comp = rle; backend = BACKEND_RLE;
            } else {
                comp = b.apct; backend = BACKEND_RAW;
            }
            out.push_back(uint8_t(b.mode));
            put16(out, uint16_t(b.apct.size()));
            put16(out, uint16_t(comp.size()));
            out.push_back(backend);
            out.insert(out.end(), comp.begin(), comp.end());
        }
        return out;
    }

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

        // shared tables
        std::array<DecTable, NUM_MODES> tables;
        for (int m = 0; m < NUM_MODES; ++m)
            deserialize_table(stream, pos, tables[m]);

        MDCT mdct;
        std::vector<float> overlap(MDCT_N / 2, 0.0f);
        std::vector<int32_t> dwt_state;
        size_t decoded = 0;

        while (pos + 7 <= stream.size() && decoded < total) {
            Mode mode = static_cast<Mode>(stream[pos++]);
            uint16_t payload_size = get16(stream, pos);
            uint16_t comp_size = get16(stream, pos);
            uint8_t backend = stream[pos++];
            if (pos + comp_size > stream.size()) break;

            std::vector<uint8_t> comp(stream.begin() + pos,
                                      stream.begin() + pos + comp_size);
            pos += comp_size;

            std::vector<uint8_t> apct;
            if (backend == BACKEND_HUFF)
                apct = unpack(tables[mode], comp.data(), comp.size(), payload_size);
            else if (backend == BACKEND_RLE)
                apct = rle_decode(comp.data(), comp.size(), payload_size);
            else
                apct = comp;

            std::vector<uint8_t> payload = apct_decode(apct);
            size_t p2 = 0;
            size_t before = out.size();
            switch (mode) {
                case MODE_RAW:
                    for (size_t i = 0; i + 1 < payload.size(); i += 2)
                        out.push_back(float(int16_t(
                            payload[i] | (payload[i + 1] << 8))) / 32767.0f);
                    break;
                case MODE_MDCT:    decode_mdct(payload, sample_rate, mdct, overlap, out); break;
                case MODE_LPC:     decode_lpc(payload, out); break;
                case MODE_CARRIER: decode_carrier(payload, q, BLOCK, out); break;
                case MODE_NOISE:   decode_noise(payload, BLOCK, out); break;
                case MODE_DWT:     decode_dwt(payload, p2, dwt_state, out); break;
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
            m.snr_db  = float(10.0 * std::log10(sp / np));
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
        std::cout << " HYBRID AUDIO COMPRESSOR TEST (v2)\n";
        std::cout << " DWT diff-prediction + shared Huffman tables\n";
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
                    + ((i > 20000 && i < 20100) ? 0.3f : 0.0f); // transient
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
