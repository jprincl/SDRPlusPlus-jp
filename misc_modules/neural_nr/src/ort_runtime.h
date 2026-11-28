#pragma once
// Runtime loader for ONNX Runtime.
//
// neural_nr does NOT link against onnxruntime. The library is dlopen()ed at
// runtime so that a missing, incompatible or broken libonnxruntime never
// prevents the module itself from loading; instead the error text is shown in
// the module UI (there is no logcat access on the target phones).
//
// Only the ORT C API is used (function table obtained via OrtGetApiBase).

#include "onnxruntime_c_api.h"
#include <mutex>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#else
#include <dlfcn.h>
#endif

namespace neural_nr {

    class OrtRuntime {
    public:
        static OrtRuntime& get() {
            static OrtRuntime inst;
            return inst;
        }

        // Loads the library once; later calls return the cached result.
        // `extraDirs` are searched first (desktop: SDR++ root / exe folder).
        bool ensureLoaded(const std::vector<std::string>& extraDirs = {}) {
            std::lock_guard<std::mutex> lck(mtx);
            if (attempted) { return loaded; }
            attempted = true;
            loaded = load(extraDirs);
            return loaded;
        }

        bool isLoaded() {
            std::lock_guard<std::mutex> lck(mtx);
            return loaded;
        }

        // Human-readable status for the UI.
        std::string status() {
            std::lock_guard<std::mutex> lck(mtx);
            if (!attempted) { return "ONNX Runtime not loaded yet"; }
            if (!loaded) { return "ONNX Runtime error: " + error; }
            return "ONNX Runtime " + version + " (API " + std::to_string(apiVersion) + ") from " + libPath;
        }

        const OrtApi* api = nullptr;
        OrtEnv* env = nullptr;

        // Converts an OrtStatus into a message and releases it. Returns true
        // if there was no error.
        bool check(OrtStatus* st, std::string& err) {
            if (!st) { return true; }
            err = api->GetErrorMessage(st);
            api->ReleaseStatus(st);
            return false;
        }

    private:
        OrtRuntime() = default;
        // Intentionally never unloaded: ORT keeps global state and threads.

        bool load(const std::vector<std::string>& extraDirs) {
            std::vector<std::string> candidates;
#if defined(_WIN32)
            const char* libName = "onnxruntime.dll";
#elif defined(__APPLE__)
            const char* libName = "libonnxruntime.dylib";
#else
            const char* libName = "libonnxruntime.so";
#endif
            for (auto& d : extraDirs) {
                if (!d.empty()) { candidates.push_back(d + "/" + libName); }
            }
            // Plain name last: on Android this resolves to the APK's native
            // library dir (lib/<abi>/libonnxruntime.so packaged from the AAR).
            candidates.push_back(libName);
#if !defined(_WIN32) && !defined(__APPLE__) && !defined(__ANDROID__)
            candidates.push_back("libonnxruntime.so.1");
#endif

            typedef const OrtApiBase*(ORT_API_CALL * GetApiBaseFn)(void);
            GetApiBaseFn getApiBase = nullptr;
            std::string errors;
            for (auto& c : candidates) {
                std::string e;
                void* sym = openAndResolve(c, e);
                if (sym) {
                    getApiBase = (GetApiBaseFn)sym;
                    libPath = c;
                    break;
                }
                errors += (errors.empty() ? "" : "; ") + c + ": " + e;
            }
            if (!getApiBase) {
                error = "cannot load library (" + errors + ")";
                return false;
            }

            const OrtApiBase* base = getApiBase();
            if (!base) {
                error = "OrtGetApiBase() returned null";
                return false;
            }
            version = base->GetVersionString ? base->GetVersionString() : "?";

            // Prefer the API version of the vendored headers; fall back to
            // older tables (everything used here exists since API 16), which
            // lets desktop users drop in an older onnxruntime build.
            for (uint32_t v = ORT_API_VERSION; v >= 16 && !api; v--) {
                api = base->GetApi(v);
                if (api) { apiVersion = (int)v; }
            }
            if (!api) {
                error = "runtime " + version + " is too old (need API >= 16)";
                return false;
            }

            std::string err;
            if (!check(api->CreateEnv(ORT_LOGGING_LEVEL_WARNING, "neural_nr", &env), err)) {
                error = "CreateEnv failed: " + err;
                api = nullptr;
                return false;
            }
            return true;
        }

        static void* openAndResolve(const std::string& path, std::string& err) {
#ifdef _WIN32
            HMODULE h = LoadLibraryA(path.c_str());
            if (!h) {
                err = "LoadLibrary error " + std::to_string((unsigned long)GetLastError());
                return nullptr;
            }
            void* sym = (void*)GetProcAddress(h, "OrtGetApiBase");
            if (!sym) { err = "OrtGetApiBase not exported"; }
            return sym;
#else
            void* h = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
            if (!h) {
                const char* e = dlerror();
                err = e ? e : "dlopen failed";
                return nullptr;
            }
            void* sym = dlsym(h, "OrtGetApiBase");
            if (!sym) {
                const char* e = dlerror();
                err = e ? e : "OrtGetApiBase not exported";
            }
            return sym;
#endif
        }

        std::mutex mtx;
        bool attempted = false;
        bool loaded = false;
        std::string error;
        std::string version;
        std::string libPath;
        int apiVersion = 0;
    };

}
