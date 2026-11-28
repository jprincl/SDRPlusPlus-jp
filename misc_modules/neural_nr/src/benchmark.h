#pragma once
// Phase 2 benchmark: runs DPDFNet models frame by frame on synthetic input
// (silence or white noise) in a background thread and measures the time per
// model frame. Not connected to the audio chain.
//
// Two pacing modes:
//  - paced: one frame per hop period (10 ms), like real-time streaming. This is
//    the realistic number on phones, where DVFS / big.LITTLE scheduling lowers
//    clocks when the thread is mostly idle;
//  - max speed: frames back to back (pure compute cost, best case clocks).

#include "model_store.h"
#include "ort_model.h"
#include "thread_perf.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace neural_nr {

    struct BenchConfig {
        std::vector<ModelEntry> models;
        bool noiseInput = true;  // false = digital silence
        bool paced = true;
        bool xnnpack = false;
        bool fastCores = true;   // same thread tuning as the live NR worker
        int frames = 1000;
    };

    struct BenchResult {
        std::string name;
        std::string state;   // "queued", "loading", "running", "done", "error", "stopped"
        std::string error;
        std::string io;
        std::string provider;
        std::string sched;   // thread tuning applied (priority, affinity, ADPF)
        int lastCpu = -1;
        double loadMs = 0;
        double periodMs = 10.0;
        int64_t freqBins = 0;
        int64_t stateSize = 0;
        int framesDone = 0;
        int framesTotal = 0;
        double avgUs = 0, p50Us = 0, p99Us = 0, maxUs = 0;
        double rtAvgPct = 0, rtMaxPct = 0;  // frame time / hop period
        int lateFrames = 0;                 // frames slower than the hop period
    };

    class Benchmark {
    public:
        ~Benchmark() { stop(); }

        bool isRunning() { return running.load(); }

        void start(const BenchConfig& cfg) {
            stop();
            {
                std::lock_guard<std::mutex> lck(mtx);
                res.clear();
                for (auto& m : cfg.models) {
                    BenchResult r;
                    r.name = m.name;
                    r.state = "queued";
                    r.framesTotal = cfg.frames;
                    res.push_back(r);
                }
            }
            stopReq = false;
            running = true;
            worker = std::thread(&Benchmark::workerMain, this, cfg);
        }

        void stop() {
            stopReq = true;
            if (worker.joinable()) { worker.join(); }
            running = false;
        }

        std::vector<BenchResult> results() {
            std::lock_guard<std::mutex> lck(mtx);
            return res;
        }

    private:
        static constexpr int WARMUP_FRAMES = 50;
        static constexpr int NOISE_FRAMES = 64;  // distinct precomputed input frames

        void update(size_t idx, const BenchResult& r) {
            std::lock_guard<std::mutex> lck(mtx);
            if (idx < res.size()) { res[idx] = r; }
        }

        // Ceva DPDFNet uses a Vorbis window.
        static float vorbis(int n, int N) {
            double s = std::sin(M_PI * (n + 0.5) / N);
            return (float)std::sin(M_PI / 2.0 * s * s);
        }

        // Builds input spectra: windowed STFT frames of white noise at about
        // -26 dBFS, or all zeros. Computed before timing starts.
        static std::vector<std::vector<float>> makeInputs(int64_t bins, bool noise) {
            int nfft = (int)(2 * (bins - 1));
            std::vector<std::vector<float>> frames(noise ? NOISE_FRAMES : 1, std::vector<float>((size_t)bins * 2, 0.0f));
            if (!noise || nfft <= 0) { return frames; }
            std::mt19937 rng(12345);
            std::normal_distribution<float> gauss(0.0f, 0.05f);
            std::vector<float> x(nfft);
            for (auto& fr : frames) {
                for (int n = 0; n < nfft; n++) { x[n] = gauss(rng) * vorbis(n, nfft); }
                for (int64_t k = 0; k < bins; k++) {
                    double re = 0, im = 0;
                    for (int n = 0; n < nfft; n++) {
                        double a = -2.0 * M_PI * (double)k * n / nfft;
                        re += x[n] * std::cos(a);
                        im += x[n] * std::sin(a);
                    }
                    fr[2 * k] = (float)re;
                    fr[2 * k + 1] = (float)im;
                }
            }
            return frames;
        }

        static double percentile(std::vector<double> v, double p) {
            if (v.empty()) { return 0; }
            std::sort(v.begin(), v.end());
            size_t i = (size_t)std::min<double>((double)v.size() - 1, std::floor(p * (double)(v.size() - 1) + 0.5));
            return v[i];
        }

        void workerMain(BenchConfig cfg) {
            using clock = std::chrono::steady_clock;
            ThreadPerf perf;
            perf.apply(cfg.fastCores, 6000000);
            for (size_t mi = 0; mi < cfg.models.size() && !stopReq; mi++) {
                BenchResult r;
                {
                    std::lock_guard<std::mutex> lck(mtx);
                    r = res[mi];
                }
                r.state = "loading";
                update(mi, r);

                OrtModel model;
                std::string err;
                auto tl0 = clock::now();
                if (!model.load(cfg.models[mi].path, err, cfg.xnnpack)) {
                    r.state = "error";
                    r.error = err;
                    update(mi, r);
                    continue;
                }
                r.loadMs = std::chrono::duration<double, std::milli>(clock::now() - tl0).count();
                r.io = model.ioSummary;
                r.provider = model.provider;
                r.sched = perf.describe();
                r.freqBins = model.freqBins;
                r.stateSize = model.stateSize;

                // Hop period from metadata (samples / rate), DPDFNet 8 kHz default 80 / 8000.
                double sr = std::atof(model.meta("sample_rate", "8000").c_str());
                double hop = std::atof(model.meta("hop_length", "80").c_str());
                if (hop > 0 && hop < 1) { hop *= sr; } // given in seconds
                if (sr <= 0 || hop <= 0 || hop >= sr) { sr = 8000; hop = 80; }
                r.periodMs = 1000.0 * hop / sr;
                double periodUs = 1000.0 * r.periodMs;

                auto inputs = makeInputs(model.freqBins, cfg.noiseInput);
                size_t specFloats = (size_t)model.freqBins * 2;

                r.state = "running";
                update(mi, r);

                std::vector<double> times;
                times.reserve(cfg.frames);
                auto period = std::chrono::duration_cast<clock::duration>(std::chrono::duration<double, std::milli>(r.periodMs));
                auto next = clock::now();
                double sum = 0;
                int total = WARMUP_FRAMES + cfg.frames;
                for (int f = 0; f < total && !stopReq; f++) {
                    const auto& in = inputs[(size_t)f % inputs.size()];
                    std::copy(in.begin(), in.begin() + specFloats, model.specInput());

                    auto t0 = clock::now();
                    bool ok = model.run(err);
                    auto t1 = clock::now();
                    if (!ok) {
                        r.state = "error";
                        r.error = "Run failed: " + err;
                        break;
                    }

                    perf.report((int64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
                    r.lastCpu = perf.cpu();
                    if (f >= WARMUP_FRAMES) {
                        double us = std::chrono::duration<double, std::micro>(t1 - t0).count();
                        times.push_back(us);
                        sum += us;
                        r.framesDone = (int)times.size();
                        r.maxUs = std::max(r.maxUs, us);
                        if (us > periodUs) { r.lateFrames++; }
                        if (r.framesDone % 50 == 0) {
                            r.avgUs = sum / r.framesDone;
                            r.rtAvgPct = 100.0 * r.avgUs / periodUs;
                            r.rtMaxPct = 100.0 * r.maxUs / periodUs;
                            update(mi, r);
                        }
                    }

                    if (cfg.paced) {
                        next += period;
                        auto now = clock::now();
                        if (next > now) { std::this_thread::sleep_until(next); }
                        else { next = now; } // fell behind: do not try to catch up in a burst
                    }
                }

                if (r.state != "error") { r.state = stopReq ? "stopped" : "done"; }
                if (!times.empty()) {
                    r.avgUs = sum / (double)times.size();
                    r.p50Us = percentile(times, 0.50);
                    r.p99Us = percentile(times, 0.99);
                    r.rtAvgPct = 100.0 * r.avgUs / periodUs;
                    r.rtMaxPct = 100.0 * r.maxUs / periodUs;
                }
                update(mi, r);
            }
            running = false;
        }

        std::mutex mtx;
        std::vector<BenchResult> res;
        std::thread worker;
        std::atomic<bool> running { false };
        std::atomic<bool> stopReq { false };
    };

}
