#pragma once
// Small self-contained DSP helpers for neural_nr: lock-free SPSC ring,
// windowed-sinc fractional resampler with a known (centred) delay, streaming
// STFT matching librosa/torch (Vorbis window, no normalisation) and a stereo
// delay line.

#include <dsp/types.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <vector>

namespace neural_nr {

    // ---------------------------------------------------------------------
    // Single-producer / single-consumer ring buffer. Wait-free on both sides.
    // ---------------------------------------------------------------------
    template <class T>
    class SpscRing {
    public:
        void init(size_t minCapacity) {
            size_t cap = 1;
            while (cap < minCapacity + 1) { cap <<= 1; }
            buf.assign(cap, T());
            mask = cap - 1;
            head.store(0);
            tail.store(0);
        }

        size_t capacity() const { return mask; }
        size_t available() const { return head.load(std::memory_order_acquire) - tail.load(std::memory_order_relaxed); }
        size_t space() const { return mask - (head.load(std::memory_order_relaxed) - tail.load(std::memory_order_acquire)); }

        // Producer side. Returns the number of items written.
        size_t write(const T* data, size_t n) {
            size_t h = head.load(std::memory_order_relaxed);
            size_t t = tail.load(std::memory_order_acquire);
            size_t free = mask - (h - t);
            n = std::min(n, free);
            for (size_t i = 0; i < n; i++) { buf[(h + i) & mask] = data[i]; }
            head.store(h + n, std::memory_order_release);
            return n;
        }

        // Consumer side. Returns the number of items read. `data` may be null
        // to discard.
        size_t read(T* data, size_t n) {
            size_t t = tail.load(std::memory_order_relaxed);
            size_t h = head.load(std::memory_order_acquire);
            n = std::min(n, h - t);
            if (data) {
                for (size_t i = 0; i < n; i++) { data[i] = buf[(t + i) & mask]; }
            }
            tail.store(t + n, std::memory_order_release);
            return n;
        }

        // Consumer side: drop everything currently queued.
        void drain() { tail.store(head.load(std::memory_order_acquire), std::memory_order_release); }

    private:
        std::vector<T> buf;
        size_t mask = 0;
        std::atomic<size_t> head { 0 };
        std::atomic<size_t> tail { 0 };
    };

    // ---------------------------------------------------------------------
    // Arbitrary-ratio windowed-sinc resampler (J. O. Smith style, Kaiser
    // window, interpolated coefficient table). The filter is centred, so the
    // output stream is index-aligned with the input: out[m] corresponds to
    // input time m * inRate / outRate. The price is a processing lag of
    // halfLengthIn() input samples, which callers must budget for.
    // ---------------------------------------------------------------------
    class FracResampler {
    public:
        static constexpr int ZERO_CROSSINGS = 16;
        static constexpr int TABLE_RES = 512;      // table points per zero crossing
        static constexpr double CUTOFF = 0.92;     // relative to the lower Nyquist
        static constexpr double KAISER_BETA = 8.0;

        // Half filter length in input samples for a given conversion.
        static double halfLengthIn(double inRate, double outRate) {
            double scale = std::min(1.0, outRate / inRate) * CUTOFF;
            return ZERO_CROSSINGS / scale;
        }

        void init(double inRate, double outRate) {
            step = inRate / outRate;
            scale = std::min(1.0, outRate / inRate) * CUTOFF;
            half = ZERO_CROSSINGS / scale;
            buildTable();
            reset();
        }

        void reset() {
            // History of zeros so that the first output is centred on the
            // first real input sample.
            int z = (int)std::ceil(half) + 1;
            hist.assign(z, 0.0f);
            t = (double)z;
        }

        // Appends the produced samples to `out`.
        void process(const float* in, int n, std::vector<float>& out) {
            hist.insert(hist.end(), in, in + n);
            const double last = (double)hist.size() - 1.0;
            while (t + half <= last) {
                int k0 = (int)std::ceil(t - half);
                int k1 = (int)std::floor(t + half);
                double acc = 0.0;
                for (int k = k0; k <= k1; k++) {
                    acc += (double)hist[k] * kernel((t - (double)k) * scale);
                }
                out.push_back((float)(acc * scale));
                t += step;
            }
            // Drop history that no future output can reach.
            int drop = (int)std::floor(t - half) - 1;
            if (drop > 0) {
                hist.erase(hist.begin(), hist.begin() + drop);
                t -= (double)drop;
            }
        }

    private:
        static double besselI0(double x) {
            double sum = 1.0, term = 1.0;
            for (int k = 1; k < 50; k++) {
                term *= (x / (2.0 * k)) * (x / (2.0 * k));
                sum += term;
                if (term < 1e-12 * sum) { break; }
            }
            return sum;
        }

        void buildTable() {
            int n = ZERO_CROSSINGS * TABLE_RES + 2;
            table.resize(n);
            double i0b = besselI0(KAISER_BETA);
            for (int i = 0; i < n; i++) {
                double u = (double)i / TABLE_RES;
                double sinc = (i == 0) ? 1.0 : std::sin(M_PI * u) / (M_PI * u);
                double r = u / ZERO_CROSSINGS;
                double w = (r <= 1.0) ? besselI0(KAISER_BETA * std::sqrt(1.0 - r * r)) / i0b : 0.0;
                table[i] = (float)(sinc * w);
            }
        }

        // Windowed sinc at u (in zero-crossing units), linear table lookup.
        inline double kernel(double u) const {
            u = std::fabs(u) * TABLE_RES;
            int i = (int)u;
            if (i >= (int)table.size() - 1) { return 0.0; }
            double f = u - (double)i;
            return (double)table[i] + f * ((double)table[i + 1] - (double)table[i]);
        }

        double step = 1.0, scale = 1.0, half = 1.0, t = 0.0;
        std::vector<float> table;
        std::vector<float> hist;
    };

    // ---------------------------------------------------------------------
    // Streaming STFT with the conventions of Ceva's reference pipeline
    // (librosa.stft / istft): Vorbis window of length N, hop N/2, unnormalised
    // forward DFT, inverse with 1/N and synthesis window. The Vorbis window is
    // power complementary at hop N/2, so analysis+synthesis is an identity.
    // Plain DFT with tables: N = 160 makes this negligible next to the network.
    // ---------------------------------------------------------------------
    class Stft {
    public:
        void init(int n) {
            N = n;
            bins = n / 2 + 1;
            window.resize(N);
            for (int i = 0; i < N; i++) {
                double s = std::sin(0.5 * M_PI * (i + 0.5) / (N / 2.0));
                window[i] = (float)std::sin(0.5 * M_PI * s * s);
            }
            cosT.resize((size_t)bins * N);
            sinT.resize((size_t)bins * N);
            for (int k = 0; k < bins; k++) {
                for (int i = 0; i < N; i++) {
                    double a = 2.0 * M_PI * (double)k * (double)i / (double)N;
                    cosT[(size_t)k * N + i] = (float)std::cos(a);
                    sinT[(size_t)k * N + i] = (float)std::sin(a);
                }
            }
            tmp.resize(N);
        }

        int size() const { return N; }
        int numBins() const { return bins; }

        // frame[N] -> spec[bins * 2] (re, im interleaved).
        void analyze(const float* frame, float* spec) {
            for (int i = 0; i < N; i++) { tmp[i] = frame[i] * window[i]; }
            for (int k = 0; k < bins; k++) {
                const float* c = &cosT[(size_t)k * N];
                const float* s = &sinT[(size_t)k * N];
                float re = 0.0f, im = 0.0f;
                for (int i = 0; i < N; i++) {
                    re += tmp[i] * c[i];
                    im -= tmp[i] * s[i];
                }
                spec[2 * k] = re;
                spec[2 * k + 1] = im;
            }
        }

        // spec[bins * 2] -> windowed time frame out[N] (to be overlap-added).
        void synthesize(const float* spec, float* out) {
            const float invN = 1.0f / (float)N;
            for (int i = 0; i < N; i++) {
                // DC and Nyquist: real part only (as irfft does).
                float acc = spec[0] + ((i & 1) ? -spec[2 * (bins - 1)] : spec[2 * (bins - 1)]);
                for (int k = 1; k < bins - 1; k++) {
                    size_t idx = (size_t)k * N + i;
                    acc += 2.0f * (spec[2 * k] * cosT[idx] - spec[2 * k + 1] * sinT[idx]);
                }
                out[i] = acc * invN * window[i];
            }
        }

    private:
        int N = 0, bins = 0;
        std::vector<float> window, cosT, sinT, tmp;
    };

    // ---------------------------------------------------------------------
    // Fixed stereo delay line (dry / bypass path).
    // ---------------------------------------------------------------------
    class StereoDelay {
    public:
        void init(int delaySamples) {
            delay = std::max(0, delaySamples);
            buf.assign((size_t)delay + 1, dsp::stereo_t { 0.0f, 0.0f });
            pos = 0;
        }

        int length() const { return delay; }

        void process(const dsp::stereo_t* in, dsp::stereo_t* out, int count) {
            if (delay == 0) {
                std::copy(in, in + count, out);
                return;
            }
            const size_t len = buf.size();
            for (int i = 0; i < count; i++) {
                buf[pos] = in[i];
                size_t rd = pos + 1;
                if (rd >= len) { rd = 0; }
                out[i] = buf[rd];
                pos = rd;
            }
        }

    private:
        std::vector<dsp::stereo_t> buf;
        size_t pos = 0;
        int delay = 0;
    };

}
