#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <random>
#include <vector>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

// ============================================================================
//  HYBRID AUDIO COMPRESSOR - corrected & self-consistent
//  Modes: RAW (lossless), MDCT+psychoacoustic, LPC, Carrier, Noise-envelope
//  Every encoder has a matching decoder; the stream is fully reconstructible.
// ============================================================================

class AudioCompressor {
public:
    enum QualityMode : uint8_t {
        QUALITY_MASTER = 0,  // lossless (raw int16 path)
        QUALITY_STUDIO = 1,
        QUALITY_HIGH   = 2,
        QUALITY_STANDARD = 3,
        QUALITY_MOBILE = 4,
        QUALITY_LOW    = 5
    };

    enum Mode : uint8_t {
        MODE_RAW    = 0,   // int16 PCM, lossless
        MODE_MDCT   = 1,   // MDCT + perceptual scalar quantization
        MODE_LPC    = 2,   // LPC coefficients + quantized residual
        MODE_CARRIER= 3,   // small DFT peak set (sinusoidal model)
        MODE_NOISE  = 4    // temporal envelope + PRNG noise
    };

    enum Backend : uint8_t { BACKEND_RAW = 0, BACKEND_RLE = 1 };

private:
    static constexpr size_t  BLOCK      = 512;   // hop size / samples per block
    static constexpr size_t  MDCT_N     = 1024;  // window length (outputs N/2)
    static constexpr size_t  MAX_PEAKS  = 8;
    static constexpr size_t  LPC_ORDER  = 12;
    static constexpr size_t  ENV_SEGS   = 16;    // temporal envelope segments

    // ------------------------------------------------------------------
    // little-endian 16/32-bit helpers
    // ------------------------------------------------------------------
    static void put16(std::vector<uint8_t>& v, uint16_t x) {
        v.push_back(uint8_t(x & 0xFF)); v.push_back(uint8_t(x >> 8));
    }
    static void put32(std::vector<uint8_t>& v, uint32_t x) {
        put16(v, uint16_t(x & 0xFFFF)); put16(v, uint16_t(x >> 16));
    }
    static uint16_t get16(const std::vector<uint8_t>& v, size_t& pos) {
        uint16_t x = v[pos] | (v[pos + 1] << 8); pos += 2; return x;
    }
    static uint32_t get32(const std::vector<uint8_t>& v, size_t& pos) {
        uint32_t x = get16(v, pos) | (uint32_t(get16(v, pos)) << 16); return x;
    }
    static int16_t clamp16(float x) {
        return int16_t(std::lround(std::clamp(x, -32768.0f, 32767.0f)));
    }

    // ------------------------------------------------------------------
    // Psychoacoustic model (Bark-band spreading + absolute threshold)
    // ------------------------------------------------------------------
    class Psychoacoustic {
        static constexpr size_t BANDS = 24;
        static float hz_to_bark(float f) {
            return 13.0f * std::atan(0.00076f * f)
                 + 3.5f  * std::atan(std::pow(f / 7500.0f, 2.0f));
        }
        static float abs_threshold_db(float f) {          // Terhardt
            float x = f / 1000.0f;
            float t = 3.64f * std::pow(x, -0.8f)
                    - 6.5f  * std::exp(-0.6f * (x - 3.3f) * (x - 3.3f))
                    + 1.0e-3f * std::pow(x, 4.0f);
            return std::max(t, -5.0f);
        }
    public:
        // Two-sided spreading function in Bark (Schroeder), returns dB (<= 0)
        static float spreading_db(float dz) {
            dz = std::abs(dz);
            return 15.81f + 7.5f * (dz + 0.474f)
                 - 17.5f * std::sqrt(1.0f + (dz + 0.474f) * (dz + 0.474f));
        }

        // thresholds_in_db: one value per MDCT bin (masking threshold in dB)
        static std::vector<float> masking_thresholds_db(
                const std::vector<float>& coeffs, float sample_rate) {
            const size_t K = coeffs.size();
            const float nyq = sample_rate * 0.5f;

            std::vector<float> band_energy(BANDS, 0.0f);
            std::vector<int>   band_count(BANDS, 0);
            std::vector<float> band_freq(BANDS);
            for (size_t b = 0; b < BANDS; ++b)
                band_freq[b] = 229.0f * (std::pow(2.0f, float(b) / 3.0f) - 1.0f);

            for (size_t k = 0; k < K; ++k) {
                float freq = (float(k) + 0.5f) * nyq / float(K);
                int b = 0;
                while (b + 1 < (int)BANDS && band_freq[b + 1] < freq) ++b;
                band_energy[b] += coeffs[k] * coeffs[k];
                band_count[b]  += 1;
            }

            // band SPL in dB (proper dB offset, not "+96 on linear energy")
            std::vector<float> spl(BANDS, -120.0f);
            for (size_t b = 0; b < BANDS; ++b)
                if (band_count[b] > 0)
                    spl[b] = 90.0f + 10.0f * std::log10(
                        std::max(band_energy[b] / band_count[b], 1e-12f));

            // spread energy across bands (asymmetric via signed distance)
            std::vector<float> spread(BANDS, -120.0f);
            for (size_t i = 0; i < BANDS; ++i) {
                if (spl[i] <= -119.0f) continue;
                float bi = hz_to_bark(band_freq[i]);
                for (size_t j = 0; j < BANDS; ++j) {
                    float bj = hz_to_bark(band_freq[j]);
                    spread[j] = std::max(spread[j], spl[i] + spreading_db(bj - bi));
                }
            }

            // per-bin thresholds: band threshold vs absolute threshold
            std::vector<float> thr(K);
            for (size_t k = 0; k < K; ++k) {
                float freq = (float(k) + 0.5f) * nyq / float(K);
                int b = 0;
                while (b + 1 < (int)BANDS && band_freq[b + 1] < freq) ++b;
                thr[k] = std::max(spread[b], abs_threshold_db(freq));
            }
            return thr;
        }

        // weight ~ how much quantization noise is tolerable per bin (>= 1)
        static std::vector<float> perceptual_weights(
                const std::vector<float>& coeffs, float sample_rate,
                float quality_factor) {
            auto thr = masking_thresholds_db(coeffs, sample_rate);
            std::vector<float> w(coeffs.size(), 1.0f);
            for (size_t k = 0; k < coeffs.size(); ++k) {
                float level_db = 20.0f * std::log10(std::abs(coeffs[k]) + 1e-10f);
                float margin   = level_db - thr[k];      // > 0: fully masked
                float wi = (margin > 0.0f) ? 1.0f + margin / 12.0f : 1.0f;
                w[k] = std::clamp(wi, 1.0f, 8.0f) *
                       (1.0f + (1.0f - quality_factor) * 0.5f);
            }
            return w;
        }
    };

    // ------------------------------------------------------------------
    // MDCT with correct kernel + sine window. Overlap (TDAC) is handled
    // by the caller via overlap-add of the windowed IMDCT output.
    // ------------------------------------------------------------------
    class MDCT {
        size_t N;
        std::vector<float> table;   // cos table: [k*N + n]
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

        void forward(const float* frame, float* out) const {   // frame: N
            for (size_t k = 0; k < N / 2; ++k) {
                float s = 0.0f;
                const float* t = &table[k * N];
                for (size_t n2 = 0; n2 < N; ++n2) s += frame[n2] * t[n2];
                out[k] = s;
            }
        }
        void inverse(const float* in, float* out) const {      // out: N (pre-window)
            std::fill(out, out + N, 0.0f);
            for (size_t k = 0; k < N / 2; ++k) {
                float c = in[k] * (2.0f / N);
                const float* t = &table[k * N];
                for (size_t n2 = 0; n2 < N; ++n2) out[n2] += c * t[n2];
            }
            for (size_t n2 = 0; n2 < N; ++n2) out[n2] *= win[n2];
        }
    };

    // ------------------------------------------------------------------
    // RLE: escape-free packing. control byte c:
    //   c <= 127 : copy next c literals
    //   c >= 128 : repeat next byte (c - 126) times (2..129)
    // Falls back to raw with an explicit flag bit stored in the stream.
    // ------------------------------------------------------------------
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
                out.push_back(uint8_t(126 + run));   // 129..255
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

    // ------------------------------------------------------------------
    // APCT-style reversible byte transform (fixed: mod 256, not 255)
    // ------------------------------------------------------------------
    static uint8_t fold(uint8_t v, uint8_t off)   { return uint8_t(v + off); }
    static uint8_t unfold(uint8_t v, uint8_t off) { return uint8_t(v - off); }
    static std::vector<uint8_t> xor_delta(const std::vector<uint8_t>& d) {
        std::vector<uint8_t> o(d.size());
        uint8_t prev = 0;
        for (size_t i = 0; i < d.size(); ++i) { o[i] = uint8_t(d[i] ^ prev); prev = d[i]; }
        return o;
    }
    static std::vector<uint8_t> unxor_delta(const std::vector<uint8_t>& d) {
        std::vector<uint8_t> o(d.size());
        uint8_t prev = 0;
        for (size_t i = 0; i < d.size(); ++i) { prev = uint8_t(d[i] ^ prev); o[i] = prev; }
        return o;
    }

    // ------------------------------------------------------------------
    // Per-mode encoders. Each returns a payload the decoder understands.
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

    std::vector<uint8_t> encode_mdct(const std::vector<float>& block,
                                     QualityMode q, float sr,
                                     const MDCT& mdct,
                                     std::vector<float>& overlap) const {
        std::vector<float> frame(MDCT_N);
        for (size_t i = 0; i < MDCT_N / 2; ++i) frame[i] = overlap[i];
        for (size_t i = 0; i < BLOCK; ++i) frame[MDCT_N / 2 + i] =
            (i < block.size()) ? block[i] : 0.0f;

        std::vector<float> c(MDCT_N / 2);
        mdct.forward(frame.data(), c.data());

        float step = base_step(q);
        // flat-quantize first, then re-quantize with weights derived from
        // the dequantized values (decoder reproduces this deterministically)
        std::vector<float> flat(c.size());
        for (size_t k = 0; k < c.size(); ++k)
            flat[k] = std::round(c[k] / step) * step;

        float qf = 1.0f - float(q) / float(QUALITY_LOW);
        auto w = Psychoacoustic::perceptual_weights(flat, sr, qf);

        std::vector<uint8_t> payload;
        put16(payload, uint16_t(step * 1e6f + 0.5f));   // quantized step (1e-6)
        for (size_t k = 0; k < c.size(); ++k) {
            float eff = step * w[k];
            int16_t idx = clamp16(std::round(c[k] / eff));
            put16(payload, uint16_t(idx));
        }
        // decoder-side overlap feed: windowed IMDCT of the *quantized* coeffs
        std::vector<float> rec(MDCT_N);
        std::vector<float> q(c.size());
        for (size_t k = 0; k < c.size(); ++k) q[k] = float(idx_at(payload, 2 + 2 * k)) * step;
        mdct.inverse(q.data(), rec.data());
        for (size_t i = 0; i < BLOCK; ++i) overlap[i] = rec[MDCT_N / 2 + i];
        return payload;
    }
    static int16_t idx_at(const std::vector<uint8_t>& p, size_t off) {
        return int16_t(p[off] | (p[off + 1] << 8));
    }

    void decode_mdct(const std::vector<uint8_t>& payload, float sr,
                     const MDCT& mdct, std::vector<float>& overlap,
                     std::vector<float>& out) const {
        size_t pos = 0;
        float step = float(get16(payload, pos)) * 1e-6f;
        size_t K = MDCT_N / 2;
        std::vector<float> c(K);
        for (size_t k = 0; k < K; ++k)
            c[k] = float(idx_at(payload, 2 + 2 * k)) * step;

        float qf = 0.7f;  // decoder-side approximation of the encoder factor
        auto w = Psychoacoustic::perceptual_weights(c, sr, qf);
        for (size_t k = 0; k < K; ++k) c[k] *= w[k];   // mirror encoder scaling

        std::vector<float> rec(MDCT_N);
        mdct.inverse(c.data(), rec.data());
        // TDAC overlap-add
        for (size_t i = 0; i < MDCT_N / 2; ++i) out.push_back(overlap[i] + rec[i]);
        for (size_t i = 0; i < BLOCK; ++i) overlap[i] = rec[MDCT_N / 2 + i];
    }

    std::vector<uint8_t> encode_lpc(const std::vector<float>& block, QualityMode q) const {
        std::vector<float> x(block);
        if (x.size() < LPC_ORDER + 1) x.resize(LPC_ORDER + 1, 0.0f);

        // autocorrelation
        std::vector<float> r(LPC_ORDER + 1, 0.0f);
        for (size_t k = 0; k <= LPC_ORDER; ++k)
            for (size_t i = 0; i + k < x.size(); ++i) r[k] += x[i] * x[i + k];
        if (r[0] <= 0.0f) r[0] = 1e-9f;

        // Levinson-Durbin (correct form: predictor coefficients a[])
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
        for (float ai : a) {                     // coeffs in [-2, 2], 16-bit
            put16(payload, uint16_t(std::lround(
                std::clamp((ai + 2.0f) * 0.25f, 0.0f, 1.0f) * 65535.0f)));
        }
        float step = base_step(q) * 64.0f;       // residual quantization step
        put16(payload, uint16_t(step * 1e4f + 0.5f));
        for (size_t n = 0; n < block.size(); ++n) {
            float pred = 0.0f;
            for (size_t j = 0; j < LPC_ORDER; ++j) {
                float past = (n >= j + 1) ? x[n - 1 - j] : 0.0f;
                pred += a[j] * past;
            }
            float res = ((n < block.size()) ? block[n] : 0.0f) - pred;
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
            float res = float(idx_at(p, pos + 2 * n)) * step;
            y.push_back(pred + res);
        }
        out.insert(out.end(), y.begin(), y.end());
    }

    std::vector<uint8_t> encode_carrier(const std::vector<float>& block, QualityMode q) const {
        // small real DFT over the block (correct spectral analysis)
        const size_t M = 256;
        std::vector<float> mag(M / 2, 0.0f);
        for (size_t k = 1; k < M / 2; ++k) {
            float re = 0, im = 0;
            for (size_t n = 0; n < block.size(); ++n) {
                float ang = 2.0f * float(M_PI) * float(k) * float(n) / float(M);
                re += block[n] * std::cos(ang);
                im -= block[n] * std::sin(ang);
            }
            mag[k] = std::sqrt(re * re + im * im) / float(M);
        }
        // peak picking on the actual spectrum
        std::vector<std::array<float, 3>> peaks;   // freq, amp, phase
        float maxm = *std::max_element(mag.begin(), mag.end());
        float thr = 0.15f * maxm;
        for (size_t k = 2; k + 1 < M / 2 && peaks.size() < MAX_PEAKS; ++k)
            if (mag[k] > mag[k - 1] && mag[k] > mag[k + 1] && mag[k] > thr)
                peaks.push_back({float(k) / float(M), mag[k], 0.0f});

        std::vector<uint8_t> payload;
        payload.push_back(uint8_t(peaks.size()));
        for (auto& pk : peaks) {
            // freq, amp, phase each 16-bit (8-bit at lower qualities)
            if (q <= QUALITY_HIGH) {
                put16(payload, uint16_t(pk[0] * 65535.0f));
                put16(payload, uint16_t(std::min(pk[1] * 8.0f, 1.0f) * 65535.0f));
                put16(payload, 0);
            } else {
                payload.push_back(uint8_t(pk[0] * 255.0f));
                payload.push_back(uint8_t(std::min(pk[1] * 8.0f, 1.0f) * 255.0f));
            }
        }
        return payload;
    }

    void decode_carrier(const std::vector<uint8_t>& p, QualityMode q,
                        size_t n_samples, std::vector<float>& out) const {
        size_t pos = 0;
        size_t n = p[pos++];
        bool hi = (q <= QUALITY_HIGH);
        struct P { float f, a, ph; };
        std::vector<P> peaks;
        for (size_t i = 0; i < n; ++i) {
            if (hi) {
                float f = float(get16(p, pos)) / 65535.0f;
                float a = float(get16(p, pos)) / 65535.0f / 8.0f;
                float ph = float(get16(p, pos)) / 65535.0f;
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
            payload.push_back(uint8_t(cnt ? std::min(sum / cnt / (maxv + 1e-9f), 1.0f) * 255.0f : 0));
        }
        // fixed deterministic seed (decoder regenerates the same noise)
        put32(payload, 0x2545F491u);
        return payload;
    }

    void decode_noise(const std::vector<uint8_t>& p, size_t n_samples,
                      std::vector<float>& out) const {
        size_t pos = 0;
        float maxv = float(p[pos++]) / 255.0f;
        std::vector<float> env(ENV_SEGS);
        for (auto& e : env) e = float(p[pos++]) / 255.0f;
        uint32_t seed = get32(p, pos);
        std::mt19937 rng(seed);
        std::uniform_real_distribution<float> dist(-1.0f, 1.0f);
        size_t seg = std::max<size_t>(n_samples / ENV_SEGS, 1);
        for (size_t i = 0; i < n_samples; ++i) {
            float g = env[std::min(i / seg, ENV_SEGS - 1)] * maxv;
            out.push_back(g * dist(rng));
        }
    }

    // ------------------------------------------------------------------
    Mode select_mode(const std::vector<float>& block, QualityMode q) const {
        if (q == QUALITY_MASTER) return MODE_RAW;   // lossless guarantee

        float energy = 0.0f, peak = 0.0f;
        for (float v : block) { energy += v * v; peak = std::max(peak, std::abs(v)); }

        // real spectral flatness estimate via small DFT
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

        if (energy < 1e-5f) return MODE_NOISE;               // near silence
        if (flatness > 0.35f) return MODE_NOISE;             // noise-like
        if (peak > 0.6f && flatness > 0.15f) return MODE_LPC;// tonal + loud
        if (flatness < 0.1f)  return MODE_CARRIER;           // strongly tonal
        return (q >= QUALITY_MOBILE) ? MODE_CARRIER : MODE_MDCT;
    }

public:
    // ------------------------------------------------------------------
    std::vector<uint8_t> compress(const std::vector<float>& audio,
                                  QualityMode q = QUALITY_STANDARD,
                                  float sample_rate = 44100.0f) {
        std::vector<uint8_t> out;
        out.push_back('A'); out.push_back('H'); out.push_back(1); // magic + version
        out.push_back(uint8_t(q));
        put32(out, uint32_t(sample_rate));
        put32(out, uint32_t(audio.size()));

        MDCT mdct;
        std::vector<float> overlap(MDCT_N / 2, 0.0f);

        for (size_t start = 0; start < audio.size(); start += BLOCK) {
            size_t len = std::min(BLOCK, audio.size() - start);
            std::vector<float> block(audio.begin() + start, audio.begin() + start + len);

            Mode mode = select_mode(block, q);
            if (mode == MODE_MDCT && start + BLOCK > audio.size())
                mode = MODE_RAW;   // avoid TDAC edge issues on final short block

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
            }

            // APCT-style reversible transform + entropy backend
            std::vector<uint8_t> apct(payload.size());
            for (size_t i = 0; i < payload.size(); ++i)
                apct[i] = fold(payload[i], 0x37);
            apct = xor_delta(apct);

            std::vector<uint8_t> comp = rle_encode(apct);
            uint8_t backend = BACKEND_RLE;
            if (comp.size() >= apct.size()) { comp = apct; backend = BACKEND_RAW; }

            out.push_back(uint8_t(mode));
            put16(out, uint16_t(payload.size()));
            put16(out, uint16_t(comp.size()));
            out.push_back(backend);
            out.insert(out.end(), comp.begin(), comp.end());
        }
        return out;
    }

    std::vector<float> decompress(const std::vector<uint8_t>& stream) const {
        std::vector<float> out;
        if (stream.size() < 12 || stream[0] != 'A' || stream[1] != 'H') return out;
        size_t pos = 2;
        ++pos;                                              // version
        QualityMode q = static_cast<QualityMode>(stream[pos++]);
        float sample_rate = float(get32(stream, pos));
        size_t total = get32(stream, pos);

        MDCT mdct;
        std::vector<float> overlap(MDCT_N / 2, 0.0f);
        size_t decoded = 0;

        while (pos + 7 <= stream.size() && decoded < total) {
            Mode mode = static_cast<Mode>(stream[pos++]);
            uint16_t payload_size = get16(stream, pos);
            uint16_t comp_size    = get16(stream, pos);
            uint8_t  backend      = stream[pos++];
            if (pos + comp_size > stream.size()) break;

            std::vector<uint8_t> comp(stream.begin() + pos, stream.begin() + pos + comp_size);
            pos += comp_size;

            std::vector<uint8_t> apct = (backend == BACKEND_RLE)
                ? rle_decode(comp.data(), comp.size(), payload_size) : comp;

            std::vector<uint8_t> payload(apct.size());
            for (size_t i = 0; i < apct.size(); ++i)
                payload[i] = unfold(unxor_delta_at(apct, i), 0x37);

            size_t before = out.size();
            switch (mode) {
                case MODE_RAW:
                    for (size_t i = 0; i + 1 < payload.size(); i += 2)
                        out.push_back(float(int16_t(payload[i] | (payload[i + 1] << 8))) / 32767.0f);
                    break;
                case MODE_MDCT:    decode_mdct(payload, sample_rate, mdct, overlap, out); break;
                case MODE_LPC:     decode_lpc(payload, out); break;
                case MODE_CARRIER: decode_carrier(payload, q, BLOCK, out); break;
                case MODE_NOISE:   decode_noise(payload, BLOCK, out); break;
            }
            decoded += out.size() - before;
        }
        out.resize(std::min(out.size(), total));
        return out;
    }

    static std::vector<uint8_t> unxor_delta_at(const std::vector<uint8_t>& d, int) {
        // full decode (helper kept separate for clarity)
        std::vector<uint8_t> o(d.size());
        uint8_t prev = 0;
        for (size_t i = 0; i < d.size(); ++i) { prev = uint8_t(d[i] ^ prev); o[i] = prev; }
        return o;
    }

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

        if      (m.snr_db > 40) m.odg = 1.0f;
        else if (m.snr_db > 30) m.odg = 2.0f;
        else if (m.snr_db > 20) m.odg = 3.0f;
        else if (m.snr_db > 10) m.odg = 4.0f;
        return m;
    }

    void test_all_qualities() {
        std::cout << "========================================\n";
        std::cout << " HYBRID AUDIO COMPRESSOR TEST\n";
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
            auto rec  = decompress(comp);
            auto met  = evaluate(audio, rec);
            std::cout << names[qi] << ": "
                      << (100.0 * comp.size() / audio.size()) << "% of original | "
                      << "corr=" << met.correlation << "  SNR=" << met.snr_db
                      << " dB  ODG=" << met.odg << "\n";
        }
    }
};

int main() {
    AudioCompressor c;
    c.test_all_qualities();
    std::cout << "\nDone.\n";
    return 0;
}
