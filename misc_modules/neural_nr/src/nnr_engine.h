#pragma once
// Inference engine: one worker thread per radio that turns the mono audio
// stream at the AF rate into denoised audio at the AF rate.
//
//   AF rate --(in ring)--> resample to 8 kHz --> STFT (Vorbis 160 / hop 80)
//   --> DPDFNet (streamed state) --> depth mix with the noisy frame aligned to
//   the model lookahead (STFT domain, exactly like Ceva's apply_attn_limit)
//   --> iSTFT overlap-add --> resample to AF rate --(out ring)--> AF thread
//
// Index alignment (8 kHz domain): the STFT starts from a zero history, so
// step t analyses x[80t-80, 80t+80) (= librosa centre framing). The network
// returns frame t enhanced with a 4-hop advance (Ceva trims win_len*2 = 320
// samples), and step t emits the overlap-added samples [80t-80, 80t). Hence
// emitted sample i corresponds to input sample i - INDEX_DELAY_8K with
// INDEX_DELAY_8K = 4*80 + 80 = 400 (50 ms). The resamplers are centred and add
// no index delay, only processing lag.
//
// Threading: the AF thread is the producer of `in` and the consumer of `out`;
// the worker is the other side of both. Control is via atomics; the AF thread
// never blocks on the worker.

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

        // Overload: sustained frame time above this share of the hop period.
        static constexpr float OVERLOAD_LOAD = 0.95f;
        static constexpr int OVERLOAD_FRAMES = 150;  // 1.5 s
        // Frames after a reset / model load that are left out of the timing
        // statistics: the first ORT runs are much slower (lazy init, caches).
        static constexpr int STATS_SKIP_FRAMES = 20;
        // Per-frame deadline handed to Android ADPF: well below the 10 ms hop
        // so the scheduler keeps headroom.
        static constexpr int64_t ADPF_TARGET_NS = 6000000;

        NeuralEngine() {
            in.init(1 << 17);
            out.init(1 << 17);
            stft.init(NFFT);
            worker = std::thread(&NeuralEngine::workerMain, this);
        }

        ~NeuralEngine() {
            quit = true;
            notify();
            if (worker.joinable()) { worker.join(); }
        }

        // ================= UI thread =================

        // Requests a model (empty path = unload). Loading happens in the
        // worker while the AF thread is not feeding, so audio never stops.
        void requestModel(const std::string& path, bool xnnpack) {
            {
                std::lock_guard<std::mutex> lck(reqMtx);
                reqPath = path;
                reqXnnpack = xnnpack;
            }
            reqGen.fetch_add(1);
            notify();
        }

        struct Status {
            std::string text;
            bool ok = false;
            bool loading = false;
            bool failed = false;
        };

        Status status() {
            Status s;
            {
                std::lock_guard<std::mutex> lck(statusMtx);
                s.text = statusText;
            }
            s.ok = modelOk.load() && !runFailed.load();
            s.loading = loadedGen.load() != reqGen.load();
            s.failed = !s.loading && !s.ok;
            return s;
        }

        void clearOverload() {
            overload = false;
            highLoadFrames = 0;
        }

        // Android: pin the worker to the fastest cores (re-applied by the worker).
        void setFastCores(bool on) {
            fastCores = on;
            perfDirty = true;
            notify();
        }

        ThreadPerf perf;  // describe()/cpu() are safe from the UI thread

        // ================= AF thread =================

        // True when the requested model is loaded and usable.
        bool ready() const {
            return loadedGen.load() == reqGen.load() && modelOk.load() && !runFailed.load();
        }

        void requestReset(int afRate) {
            resetRate = afRate;
            resetReq.fetch_add(1);
            notify();
        }

        bool resetDone() const { return resetAck.load(std::memory_order_acquire) == resetReq.load(std::memory_order_relaxed); }

        void setFeeding(bool f) {
            feeding.store(f);
            notify();
        }

        void notify() { cv.notify_one(); }

        SpscRing<float> in;   // AF -> worker, mono at AF rate
        SpscRing<float> out;  // worker -> AF, mono at AF rate

        // ================= shared =================

        std::atomic<float> depthDb { 35.0f };
        std::atomic<bool> overload { false };

        // Diagnostics (written by the worker).
        std::atomic<float> frameAvgUs { 0.0f };
        std::atomic<float> frameMaxUs { 0.0f };
        std::atomic<float> loadPct { 0.0f };
        std::atomic<uint64_t> frames { 0 };
        std::atomic<uint64_t> lateFrames { 0 };
        std::atomic<uint64_t> outOverruns { 0 };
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

        void workerMain() {
            while (!quit) {
                bool work = false;

                if (perfDirty.exchange(false)) { perf.apply(fastCores.load(), ADPF_TARGET_NS); }

                uint32_t rq = resetReq.load(std::memory_order_acquire);
                if (rq != resetAck.load(std::memory_order_relaxed)) {
                    doReset(resetRate.load());
                    resetAck.store(rq, std::memory_order_release);
                    work = true;
                }

                if (!feeding.load()) {
                    uint32_t g = reqGen.load();
                    if (g != loadedGen.load()) {
                        loadRequested(g);
                        work = true;
                    }
                }
                else if (model && modelOk.load() && !runFailed.load()) {
                    work = processAvailable() || work;
                }

                if (!work) {
                    // Every request and every AF block notifies the worker; the
                    // timeout is only a safety net. Long while idle (battery).
                    std::unique_lock<std::mutex> lk(cvMtx);
                    cv.wait_for(lk, std::chrono::milliseconds(feeding.load() ? 2 : 100));
                }
            }
        }

        void loadRequested(uint32_t gen) {
            std::string path;
            bool xnn;
            {
                std::lock_guard<std::mutex> lck(reqMtx);
                path = reqPath;
                xnn = reqXnnpack;
            }
            modelOk = false;
            runFailed = false;
            model.reset();
            if (path.empty()) {
                setStatus("No model");
                loadedGen = gen;
                return;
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
                loadedGen = gen;
                return;
            }
            char buf[256];
            std::snprintf(buf, sizeof(buf), "Loaded %s: %s, state %lld, norm init %s, %.0f ms", baseName(path).c_str(),
                          m->provider.c_str(), (long long)m->stateSize, m->hasNormInit ? "yes" : "NO (zeros)", ms);
            setStatus(buf);
            model = std::move(m);
            modelOk = true;
            clearOverload();
            framesSinceReset = 0;
            loadedGen = gen;
        }

        void doReset(int afRate) {
            in.drain();
            if (afRate <= 0) { afRate = 48000; }
            down.init((double)afRate, (double)MODEL_RATE);
            up.init((double)MODEL_RATE, (double)afRate);
            std::fill(frameBuf, frameBuf + NFFT, 0.0f);
            std::fill(ola, ola + NFFT, 0.0f);
            for (auto& f : specHist) { std::fill(f, f + 2 * BINS, 0.0f); }
            histPos = 0;
            pending8.clear();
            pendPos = 0;
            alphaCur = alphaFor(depthDb.load());
            highLoadFrames = 0;
            framesSinceReset = 0;
            if (model) { model->resetState(); }
        }

        static float alphaFor(float db) { return std::pow(10.0f, -std::max(0.0f, db) / 20.0f); }

        // Processes whatever input is queued. Returns true if anything was done.
        bool processAvailable() {
            size_t n = in.read(inTmp, IN_CHUNK);
            if (n == 0) { return false; }

            x8.clear();
            down.process(inTmp, (int)n, x8);
            pending8.insert(pending8.end(), x8.begin(), x8.end());

            y8.clear();
            while (pending8.size() - pendPos >= (size_t)HOP) {
                if (!processFrame(&pending8[pendPos])) { return true; }
                pendPos += HOP;
            }
            if (pendPos > 0) {
                pending8.erase(pending8.begin(), pending8.begin() + pendPos);
                pendPos = 0;
            }

            if (!y8.empty()) {
                yOut.clear();
                up.process(y8.data(), (int)y8.size(), yOut);
                size_t w = out.write(yOut.data(), yOut.size());
                if (w < yOut.size()) { outOverruns++; }
            }
            return true;
        }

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

            std::copy(spec, spec + 2 * BINS, model->specInput());
            std::string err;
            if (!model->run(err)) {
                runFailed = true;
                setStatus("Inference error: " + err);
                return false;
            }
            const float* enh = model->specOutput();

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

            double us = std::chrono::duration<double, std::micro>(clock::now() - t0).count();
            perf.report((int64_t)(us * 1000.0));
            updateStats(us);
            return true;
        }

        void updateStats(double us) {
            if (statsResetRequest.exchange(false)) {
                frameAvgUs = 0; frameMaxUs = 0; loadPct = 0; frames = 0; lateFrames = 0; outOverruns = 0;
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

            // Overload guard: the averaged load must stay below the limit.
            if (frameAvgUs > OVERLOAD_LOAD * (float)HOP_US) {
                if (++highLoadFrames >= OVERLOAD_FRAMES) { overload = true; }
            }
            else {
                highLoadFrames = 0;
            }
        }

        static constexpr size_t IN_CHUNK = 4096;

        // Control
        std::thread worker;
        std::atomic<bool> quit { false };
        std::mutex cvMtx;
        std::condition_variable cv;
        std::atomic<bool> feeding { false };
        std::atomic<uint32_t> resetReq { 0 };
        std::atomic<uint32_t> resetAck { 0 };
        std::atomic<int> resetRate { 48000 };

        std::mutex reqMtx;
        std::string reqPath;
        bool reqXnnpack = false;
        std::atomic<uint32_t> reqGen { 0 };
        std::atomic<uint32_t> loadedGen { 0 };
        std::atomic<bool> modelOk { false };
        std::atomic<bool> runFailed { false };

        std::mutex statusMtx;
        std::string statusText = "No model";

        // Worker-only state
        std::unique_ptr<OrtModel> model;
        Stft stft;
        FracResampler down, up;
        float inTmp[IN_CHUNK];
        std::vector<float> x8, pending8, y8, yOut;
        size_t pendPos = 0;
        float frameBuf[NFFT] = { 0 };
        float ola[NFFT] = { 0 };
        float specHist[NOISY_OFFSET_FRAMES][2 * BINS] = { { 0 } };
        int histPos = 0;
        float alphaCur = 1.0f;
        std::atomic<int> highLoadFrames { 0 };  // also reset from the UI thread
        int framesSinceReset = 0;
        std::atomic<bool> fastCores { true };
        std::atomic<bool> perfDirty { true };
    };

}
