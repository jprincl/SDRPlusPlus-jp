#pragma once
// Scheduling help for the NR worker thread on Android.
//
// The worker does ~10 ms of work every 10 ms in short bursts. With Energy Aware
// Scheduling, Android tends to keep such a thread on an efficiency core at
// ~80 % utilisation, which leaves no headroom and causes audio underruns even
// on fast devices. Three measures, all applied from the worker thread itself:
//  1. nice -16 (Android THREAD_PRIORITY_AUDIO; allowed for app threads),
//  2. optional CPU affinity to the fastest cores (from cpuinfo_max_freq),
//  3. ADPF performance hint session (Android 13+, API 33): the system is told
//     the per-frame deadline and the actual work time, and raises clocks /
//     migrates the thread to meet it. Resolved with dlsym because minSdk is 24.
// On other platforms everything is a no-op.

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#ifdef __ANDROID__
#include <cerrno>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <sched.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace neural_nr {

    class ThreadPerf {
    public:
        ~ThreadPerf() { close(); }

        // Re-applies everything to the calling thread (the ADPF session is
        // bound to a thread id, so it is recreated).
        void rebind(bool fastCores, int64_t targetNs) {
            close();
            apply(fastCores, targetNs);
        }

        // Call from the thread to tune. `targetNs` is the per-frame deadline
        // handed to ADPF.
        void apply(bool fastCores, int64_t targetNs) {
#ifdef __ANDROID__
            std::string s;

            // 1. Priority
            if (setpriority(PRIO_PROCESS, (id_t)gettid(), -16) == 0) { s += "nice -16"; }
            else { s += std::string("nice failed (") + std::strerror(errno) + ")"; }

            // 2. Affinity
            readCpuFreqs();
            cpu_set_t set;
            CPU_ZERO(&set);
            std::string cpus;
            if (fastCores && maxFreqAll > 0) {
                for (int c = 0; c < (int)cpuMaxKHz.size(); c++) {
                    if (cpuMaxKHz[c] >= (long)(0.75 * (double)maxFreqAll)) {
                        CPU_SET(c, &set);
                        cpus += (cpus.empty() ? "" : ",") + std::to_string(c);
                    }
                }
            }
            else {
                for (int c = 0; c < (int)cpuMaxKHz.size(); c++) { CPU_SET(c, &set); }
                cpus = "all";
            }
            if (!cpuMaxKHz.empty() && sched_setaffinity(0, sizeof(set), &set) == 0) { s += ", CPUs " + cpus; }
            else if (cpuMaxKHz.empty()) { s += ", CPU list unknown"; }
            else { s += std::string(", affinity failed (") + std::strerror(errno) + ")"; }

            // 3. ADPF
            if (!session) { createSession(targetNs); }
            if (session) { s += ", ADPF on (target " + std::to_string((int)(targetNs / 1000000)) + " ms)"; }
            else { s += ", ADPF " + adpfError; }

            std::lock_guard<std::mutex> lck(mtx);
            desc = s;
#else
            (void)fastCores;
            (void)targetNs;
            std::lock_guard<std::mutex> lck(mtx);
            desc = "default scheduling";
#endif
        }

        // Reports the actual work time of one frame (worker thread).
        void report(int64_t actualNs) {
#ifdef __ANDROID__
            if (session && fnReport) { fnReport(session, actualNs > 0 ? actualNs : 1); }
            currentCpu.store(sched_getcpu(), std::memory_order_relaxed);
#else
            (void)actualNs;
#endif
        }

        void close() {
#ifdef __ANDROID__
            if (session && fnClose) { fnClose(session); }
            session = nullptr;
#endif
        }

        std::string describe() {
            std::lock_guard<std::mutex> lck(mtx);
            return desc;
        }

        // CPU the worker last ran on, and that CPU's max clock (MHz), or -1.
        int cpu() const { return currentCpu.load(std::memory_order_relaxed); }
        int cpuMaxMHz(int c) const {
            if (!freqsReady.load(std::memory_order_acquire) || c < 0 || c >= (int)cpuMaxKHz.size()) { return -1; }
            return (int)(cpuMaxKHz[c] / 1000);
        }
        int fastestMHz() const { return freqsReady.load(std::memory_order_acquire) ? (int)(maxFreqAll / 1000) : -1; }

    private:
#ifdef __ANDROID__
        typedef void* (*GetManagerFn)();
        typedef void* (*CreateSessionFn)(void*, const int32_t*, size_t, int64_t);
        typedef int (*ReportFn)(void*, int64_t);
        typedef void (*CloseFn)(void*);

        void readCpuFreqs() {
            if (!cpuMaxKHz.empty()) { return; }
            long n = sysconf(_SC_NPROCESSORS_CONF);
            for (int c = 0; c < n && c < CPU_SETSIZE; c++) {
                long khz = 0;
                std::ifstream f("/sys/devices/system/cpu/cpu" + std::to_string(c) + "/cpufreq/cpuinfo_max_freq");
                if (f) { f >> khz; }
                cpuMaxKHz.push_back(khz);
                if (khz > maxFreqAll) { maxFreqAll = khz; }
            }
            // Written once by the worker; the UI only reads after this flag.
            freqsReady.store(true, std::memory_order_release);
        }

        void createSession(int64_t targetNs) {
            void* lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
            if (!lib) {
                adpfError = "unavailable (no libandroid)";
                return;
            }
            auto getManager = (GetManagerFn)dlsym(lib, "APerformanceHint_getManager");
            auto create = (CreateSessionFn)dlsym(lib, "APerformanceHint_createSession");
            fnReport = (ReportFn)dlsym(lib, "APerformanceHint_reportActualWorkDuration");
            fnClose = (CloseFn)dlsym(lib, "APerformanceHint_closeSession");
            if (!getManager || !create || !fnReport || !fnClose) {
                adpfError = "unavailable (needs Android 13+)";
                return;
            }
            void* mgr = getManager();
            if (!mgr) {
                adpfError = "unavailable (no manager)";
                return;
            }
            int32_t tid = (int32_t)gettid();
            session = create(mgr, &tid, 1, targetNs);
            if (!session) { adpfError = "not supported on this device"; }
        }

        void* session = nullptr;
        ReportFn fnReport = nullptr;
        CloseFn fnClose = nullptr;
        std::string adpfError;
#endif
        std::vector<long> cpuMaxKHz;
        long maxFreqAll = 0;
        std::atomic<bool> freqsReady { false };
        std::atomic<int> currentCpu { -1 };
        std::mutex mtx;
        std::string desc = "not applied";
    };

}
