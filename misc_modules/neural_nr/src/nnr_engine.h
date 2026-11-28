#pragma once
// Inference engine for one radio. The signal processing runs synchronously in
// the caller's thread (the radio's AF chain thread), like every other SDR++ DSP
// block: audio arrives in bursts (e.g. after a retune) and an asynchronous
// worker with a fixed buffer cannot absorb them, while the audio sink's buffer
// downstream can. Only model loading runs in a background thread, so audio
// never stops while a model loads.
//
//   mono at AF rate -> resample to 8 kHz -> STFT (Vorbis 160 / hop 80)
//   -> DPDFNet (streamed state) -> depth mix with the noisy frame aligned to
//   the model lookahead (STFT domain, exactly like Ceva's apply_attn_limit)
//   -> iSTFT overlap-add -> resample to AF rate -> output FIFO
//
// Index alignment (8 kHz domain): the STFT starts from a zero history, so
// step t analyses x[80t-80, 80t+80) (= librosa centre framing). The network
// returns frame t enhanced with a 4-hop advance (Ceva trims win_len*2 = 320
// samples), and step t emits the overlap-added samples [80t-80, 80t). Hence
// output sample i corresponds to input sample i - INDEX_DELAY_8K with
// INDEX_DELAY_8K = 4*80 + 80 = 400 (50 ms). The resamplers are centred and add
// no index delay, only a bounded processing lag (see maxLagSamples()).

#include "dsp_util.h"
#include "ort_model.h"
#include "thread_perf.h"
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace neural_nr {

    class NeuralEngine {
    public:
        static constexpr int MODEL_RATE = 8000;
        static constexpr int NFFT = 160;
        static constexpr int HOP = 80;
        static constexpr int BINS = NFFT / 2 + 1;
        static constexpr int NOISY_OFFSET_FRAMES = 4;  // Ceva ATTN_LIMIT_NOISY_FRAME_OFFSET
        static constexpr int INDEX_DELAY_8K = NOISY_OFFSET_FRAMES * HOP + HOP;
        static constexpr double HOP_US = 1e6 * HOP / MODEL_RATE;
        // Frames after a reset / model load left out of the timing statistics:
        // the first ORT runs are much slower (lazy init, caches).
        static constexpr int STATS_SKIP_FRAMES = 20;
        // Per-frame deadline handed to Android ADPF (well below the 10 ms hop).
        static constexpr int64_t ADPF_TARGET_NS = 6000000;

        NeuralEngine() {
            stft.init(NFFT);
            loader = std::thread(&NeuralEngine::loaderMain, this);
        }

        ~NeuralEngine() {
            {
                std::lock_guard<std::mutex> lck(loadMtx);
                quit = true;
            }
            loadCv.notify_one();
            if (loader.joinable()) { loader.join(); }
        }

        // Upper bound of the processing lag (output count behind input count)
        // in AF samples. The AF block prefills this many samples so its output
        // FIFO can never run dry.
        static int maxLagSamples(int afRate) {
            double r = (double)afRate / MODEL_RATE;  // AF samples per 8 kHz sample
            // Downsampler: waits for half a filter of input, plus one output step.
            double down = std::ceil(FracResampler::halfLengthIn((double)afRate, MODEL_RATE)) + 2.0 + std::ceil(r);
            // Up to HOP-1 samples at 8 kHz wait for a complete hop.
            double hop = (double)(HOP - 1) * r;
            // Upsampler: waits for half a filter of 8 kHz input.
            double up = (std::ceil(FracResampler::halfLengthIn(MODEL_RATE, (double)afRate)) + 2.0) * r;
            return (int)std::ceil(down + hop + up) + 16;
        }

        // ================= UI thread =================

        // Requests a model (empty path = unload). Loaded in the background; the
        // AF thread adopts it while NR is off (bypass), so audio never stops.
        void requestModel(const std::string& path, bool xnnpack) {
            {
                std::lock_guard<std::mutex> lck(loadMtx);
                reqPath = path;
                reqXnnpack = xnnpack;
                reqGen++;
                reqGenAtomic.store(reqGen);
            }
            loadCv.notify_one();
        }

        struct Status {
            std::string text;
            bool ok = false;
            bool loading = false;
        };

        Status status() {
            Status s;
            {
                std::lock_guard<std::mutex> lck(statusMtx);
                s.text = statusText;
            }
            s.loading = loadedGenAtomic.load() != reqGenAtomic.load();
            s.ok = !s.loading && loadOk.load() && !runFailed.load();
            return s;
        }

        // Android: pin the processing thread to the fastest cores.
        void setFastCores(bool on) {
            fastCores = on;
            perfDirty = true;
        }

        ThreadPerf perf;  // describe()/cpu() are safe from the UI thread

        // ================= AF thread =================

        // Applies the thread tuning to the calling thread (again after the
        // chain restarted the thread or the option changed).
        void applyPerf() {
            std::thread::id me = std::this_thread::get_id();
            if (me != perfThread || perfDirty.exchange(false)) {
                perf.rebind(fastCores.load(), ADPF_TARGET_NS);
                perfThread = me;
            }
        }

        // Takes over a freshly loaded model. Call only while NR is bypassed.
        void adoptPendingModel() {
            if (pendingGenAtomic.load(std::memory_order_acquire) == currentGen) { return; }
            std::unique_lock<std::mutex> lck(loadMtx, std::try_to_lock);
            // Never block the audio thread, and never destroy an ORT session
            // here: wait until the loader has disposed of the previous one.
            if (!lck.owns_lock() || retired) { return; }
            retired = std::move(current);        // destroyed by the loader thread
            current = std::move(pending);
            currentGen = pendingGen;
            runFailed = false;
            framesSinceReset = 0;
            lck.unlock();
            loadCv.notify_one();
        }

        // True if the requested model is loaded, adopted and working.
        bool modelReady() const {
            return current && currentGen == reqGenAtomic.load() && !runFailed.load();
        }

        void reset(int afRate) {
            if (afRate <= 0) { afRate = 48000; }
            down.init((double)afRate, (double)MODEL_RATE);
            up.init((double)MODEL_RATE, (double)afRate);
            std::fill(frameBuf, frameBuf + NFFT, 0.0f);
            std::fill(ola, ola + NFFT, 0.0f);
            for (auto& f : specHist) { std::fill(f, f + 2 * BINS, 0.0f); }
            histPos = 0;
            pending8.clear();
            x8.clear();
            y8.clear();
            outBuf.clear();
            outPos = 0;
            alphaCur = alphaFor(depthDb.load());
            framesSinceReset = 0;
            if (current) { current->resetState(); }
        }

        // Processes `n` mono samples; the result is appended to the output
        // FIFO. Returns false after an inference error (see status()).
        bool process(const float* in, int n) {
            if (!current || runFailed.load()) { return false; }
            x8.clear();
            down.process(in, n, x8);
            pending8.insert(pending8.end(), x8.begin(), x8.end());

            y8.clear();
            size_t pos = 0;
            while (pending8.size() - pos >= (size_t)HOP) {
                if (!processFrame(&pending8[pos])) { return false; }
                pos += HOP;
            }
            if (pos > 0) { pending8.erase(pending8.begin(), pending8.begin() + pos); }

            if (!y8.empty()) {
                // Compact the FIFO now and then instead of on every read.
                if (outPos > 8192) {
                    outBuf.erase(outBuf.begin(), outBuf.begin() + outPos);
                    outPos = 0;
                }
                up.process(y8.data(), (int)y8.size(), outBuf);
            }
            return true;
        }

        size_t outAvailable() const { return outBuf.size() - outPos; }

        int popOutput(float* dst, int n) {
            int k = (int)std::min<size_t>((size_t)n, outAvailable());
            std::copy(outBuf.begin() + outPos, outBuf.begin() + outPos + k, dst);
            outPos += k;
            return k;
        }

        // ================= shared =================

        std::atomic<float> depthDb { 35.0f };

        // Diagnostics (written by the AF thread).
        std::atomic<float> frameAvgUs { 0.0f };
        std::atomic<float> frameMaxUs { 0.0f };
        std::atomic<float> loadPct { 0.0f };     // average frame time / hop period
        std::atomic<uint64_t> frames { 0 };
        std::atomic<uint64_t> lateFrames { 0 };
        std::atomic<bool> statsResetRequest { false };

    private:
        void setStatus(const std::string& s) {
            std::lock_guard<std::mutex> lck(statusMtx);
            statusText = s;
        }

        static std::string baseName(const std::string& p) {
            size_t s = p.find_last_of("/\\");
            return (s == std::string::npos) ? p : p.substr(s + 1);
        }

        // ---- loader thread ----

        void loaderMain() {
            std::unique_lock<std::mutex> lck(loadMtx);
            while (!quit) {
                // Dispose of a model the AF thread has replaced.
                if (retired) {
                    auto old = std::move(retired);
                    lck.unlock();
                    old.reset();
                    lck.lock();
                    continue;
                }
                if (reqGen != loadedGen) {
                    uint32_t gen = reqGen;
                    std::string path = reqPath;
                    bool xnn = reqXnnpack;
                    lck.unlock();
                    std::unique_ptr<OrtModel> m;
                    bool ok = loadModel(path, xnn, m);
                    lck.lock();
                    // A newer request supersedes this result; loop again.
                    if (gen == reqGen) {
                        pending = std::move(m);
                        pendingGen = gen;
                        pendingGenAtomic.store(gen, std::memory_order_release);
                        loadOk = ok;
                    }
                    loadedGen = gen;
                    loadedGenAtomic.store(gen);
                    continue;
                }
                loadCv.wait(lck);
            }
        }

        bool loadModel(const std::string& path, bool xnn, std::unique_ptr<OrtModel>& out) {
            if (path.empty()) {
                setStatus("No model");
                return false;
            }
            setStatus("Loading " + baseName(path) + "...");
            auto m = std::make_unique<OrtModel>();
            std::string err;
            auto t0 = std::chrono::steady_clock::now();
            bool ok = m->load(path, err, xnn);
            double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            if (ok) {
                // The pipeline is fixed to 8 kHz DPDFNet (81 bins, hop 80).
                double sr = std::atof(m->meta("sample_rate", "8000").c_str());
                if (m->freqBins != BINS || (sr > 0 && (int)sr != MODEL_RATE)) {
                    ok = false;
                    err = "unsupported model: need 8 kHz DPDFNet (81 bins), got " + std::to_string((long long)m->freqBins)
                          + " bins at " + std::to_string((int)sr) + " Hz";
                }
            }
            if (!ok) {
                setStatus("Model error: " + err);
                return false;
            }
            char buf[256];
            std::snprintf(buf, sizeof(buf), "Loaded %s: %s, state %lld, norm init %s, %.0f ms", baseName(path).c_str(),
                          m->provider.c_str(), (long long)m->stateSize, m->hasNormInit ? "yes" : "NO (zeros)", ms);
            setStatus(buf);
            out = std::move(m);
            return true;
        }

        // ---- AF thread ----

        static float alphaFor(float db) { return std::pow(10.0f, -std::max(0.0f, db) / 20.0f); }

        bool processFrame(const float* hop) {
            using clock = std::chrono::steady_clock;
            auto t0 = clock::now();

            // Slide the analysis frame by one hop.
            std::copy(frameBuf + HOP, frameBuf + NFFT, frameBuf);
            std::copy(hop, hop + HOP, frameBuf + HOP);
            float* spec = specHist[histPos];  // holds frame t-4 until overwritten below
            float noisy[2 * BINS];
            std::copy(spec, spec + 2 * BINS, noisy);
            stft.analyze(frameBuf, spec);      // frame t, kept as future noisy reference
            histPos = (histPos + 1) % NOISY_OFFSET_FRAMES;

            std::copy(spec, spec + 2 * BINS, current->specInput());
            std::string err;
            if (!current->run(err)) {
                runFailed = true;
                setStatus("Inference error: " + err);
                return false;
            }
            const float* enh = current->specOutput();

            // Depth = attenuation limit: alpha * noisy[t-4] + (1 - alpha) * enh[t].
            float target = alphaFor(depthDb.load(std::memory_order_relaxed));
            alphaCur += 0.25f * (target - alphaCur);  // ~40 ms smoothing, no zipper noise
            float mix[2 * BINS];
            for (int j = 0; j < 2 * BINS; j++) { mix[j] = alphaCur * noisy[j] + (1.0f - alphaCur) * enh[j]; }

            float synth[NFFT];
            stft.synthesize(mix, synth);
            for (int i = 0; i < NFFT; i++) { ola[i] += synth[i]; }
            y8.insert(y8.end(), ola, ola + HOP);
            std::copy(ola + HOP, ola + NFFT, ola);
            std::fill(ola + HOP, ola + NFFT, 0.0f);

            int64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - t0).count();
            perf.report(ns);
            updateStats((double)ns / 1000.0);
            return true;
        }

        void updateStats(double us) {
            if (statsResetRequest.exchange(false)) {
                frameAvgUs = 0; frameMaxUs = 0; loadPct = 0; frames = 0; lateFrames = 0;
            }
            if (framesSinceReset < STATS_SKIP_FRAMES) {
                framesSinceReset++;
                return;
            }
            bool first = frames.load() == 0;
            const float a = 0.02f;
            frameAvgUs = first ? (float)us : frameAvgUs + a * ((float)us - frameAvgUs);
            if ((float)us > frameMaxUs) { frameMaxUs = (float)us; }
            loadPct = 100.0f * frameAvgUs / (float)HOP_US;
            if (us > HOP_US) { lateFrames++; }
            frames++;
        }

        // Loader / request state (guarded by loadMtx)
        std::thread loader;
        std::mutex loadMtx;
        std::condition_variable loadCv;
        bool quit = false;
        std::string reqPath;
        bool reqXnnpack = false;
        uint32_t reqGen = 0;
        uint32_t loadedGen = 0;
        std::unique_ptr<OrtModel> pending;
        uint32_t pendingGen = 0;
        std::unique_ptr<OrtModel> retired;

        std::atomic<uint32_t> reqGenAtomic { 0 };
        std::atomic<uint32_t> loadedGenAtomic { 0 };
        std::atomic<uint32_t> pendingGenAtomic { 0 };
        std::atomic<bool> loadOk { false };
        std::atomic<bool> runFailed { false };

        std::mutex statusMtx;
        std::string statusText = "No model";

        std::atomic<bool> fastCores { true };
        std::atomic<bool> perfDirty { true };

        // AF-thread state
        std::thread::id perfThread;
        std::unique_ptr<OrtModel> current;
        uint32_t currentGen = 0;
        Stft stft;
        FracResampler down, up;
        std::vector<float> x8, pending8, y8, outBuf;
        size_t outPos = 0;
        float frameBuf[NFFT] = { 0 };
        float ola[NFFT] = { 0 };
        float specHist[NOISY_OFFSET_FRAMES][2 * BINS] = { { 0 } };
        int histPos = 0;
        float alphaCur = 1.0f;
        int framesSinceReset = 0;
    };

}
