#pragma once
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

namespace neural_nr {

    // One selectable model file. The display name is the file name without
    // extension, as in the SDR# plugin.
    struct ModelEntry {
        std::string name;
        std::string path;
        uintmax_t size = 0;
    };

    inline std::string toLower(std::string s) {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
        return s;
    }

    // Lists *.onnx files in `dir`, sorted case-insensitively by name (SDR#
    // sorts its *.umf list with OrdinalIgnoreCase). On failure returns an
    // empty list and a human-readable reason in `error`.
    inline std::vector<ModelEntry> scanModels(const std::string& dir, std::string& error) {
        namespace fs = std::filesystem;
        std::vector<ModelEntry> list;
        error.clear();

        if (dir.empty()) {
            error = "No model folder set";
            return list;
        }
        std::error_code ec;
        fs::path p(dir);
        if (!fs::exists(p, ec)) {
            error = ec ? ("Cannot access folder: " + ec.message()) : "Folder does not exist";
            return list;
        }
        if (!fs::is_directory(p, ec)) {
            error = "Path is not a folder";
            return list;
        }

        fs::directory_iterator it(p, ec);
        if (ec) {
            // On Android this is the typical symptom of a missing
            // "All files access" permission.
            error = "Cannot list folder: " + ec.message();
            return list;
        }
        for (; it != fs::directory_iterator(); it.increment(ec)) {
            if (ec) { break; }
            std::error_code fec;
            if (!it->is_regular_file(fec)) { continue; }
            const fs::path& fp = it->path();
            if (toLower(fp.extension().string()) != ".onnx") { continue; }
            ModelEntry e;
            e.name = fp.stem().string();
            e.path = fp.string();
            e.size = it->file_size(fec);
            list.push_back(e);
        }
        std::sort(list.begin(), list.end(), [](const ModelEntry& a, const ModelEntry& b) {
            return toLower(a.name) < toLower(b.name);
        });
        if (list.empty()) { error = "No *.onnx models in folder"; }
        return list;
    }

    // Result of a cheap sanity check of a model file (phase 1: no inference).
    struct ModelCheck {
        bool ok = false;
        std::string message;
        int64_t irVersion = -1;
    };

    // Verifies the file is readable and starts like a serialized ONNX
    // ModelProto: field 1 (ir_version), wire type varint => tag byte 0x08.
    inline ModelCheck checkModelFile(const std::string& path) {
        ModelCheck res;
        FILE* f = std::fopen(path.c_str(), "rb");
        if (!f) {
            res.message = "Cannot open file";
            return res;
        }
        unsigned char buf[16] = { 0 };
        size_t n = std::fread(buf, 1, sizeof(buf), f);
        std::fclose(f);
        if (n < 2) {
            res.message = "File is empty or truncated";
            return res;
        }
        if (buf[0] != 0x08) {
            res.message = "Not an ONNX file (unexpected header)";
            return res;
        }
        int64_t v = 0;
        int shift = 0;
        size_t i = 1;
        for (; i < n && shift < 63; i++, shift += 7) {
            v |= (int64_t)(buf[i] & 0x7F) << shift;
            if (!(buf[i] & 0x80)) { break; }
        }
        if (i >= n || v < 1 || v > 100) {
            res.message = "Not an ONNX file (bad ir_version)";
            return res;
        }
        res.ok = true;
        res.irVersion = v;
        return res;
    }

}
