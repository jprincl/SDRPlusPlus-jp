# neural_nr – Neural Noise Reduction

Audio noise reduction for SDR++ radios based on the **DPDFNet** speech
enhancement network by Ceva (DeepFilterNet2 + dual-path RNN). The module
mirrors the parameters and behaviour of the SDR# plugin *Audio Neural Noise
Reduction* with the *Communications* model, but uses the original open
models published by Ceva.

> Status: **phase 2 – full audio integration.** Verification against SDR#
> (phase 4) is pending.

## Signal path

```
radio AF (stereo, sink rate, e.g. 48 kHz)
 ├─ dry: stereo delay line (same latency as the NR path) ──────────────┐
 └─ NR:  (L+R)/2 → resample to 8 kHz → STFT (Vorbis 160, hop 80)        │ crossfade
         → DPDFNet (streamed GRU/normalisation state)                   │ (30 ms)
         → Depth mix with the noisy frame aligned to the lookahead      │
         → inverse STFT → resample to sink rate → mono, L = R ──────────┘
```

- The network runs in its own worker thread; the audio thread never waits for it.
- **Depth** is the attenuation limit of Ceva's reference: `alpha = 10^(-Depth/20)`,
  `out = alpha · noisy[t−4] + (1 − alpha) · enhanced[t]`, in the STFT domain at 8 kHz.
- **Bypass**: the block always stays in the radio's audio chain. When NR is off, the dry
  signal goes through the delay line and inference is skipped entirely. Switching on/off
  crossfades; when switching on, the network state is reset and the fade-in starts after
  a warm-up (lookahead plus 8 frames).
- **Model change** (or XNNPACK toggle): NR fades to the dry path, the new model loads in the
  background, then NR fades back in. Audio never stops.
- **Latency** is constant (shown in *Diagnostics*), about 100–120 ms at 48 kHz: 50 ms of
  STFT and model lookahead, plus buffering for the hand-off between the audio and worker threads.

## Overload protection

If the NR thread stalls for more than one audio block, NR resyncs by itself: it crossfades to
the dry path, resets and fades back in (you briefly hear the unprocessed signal). If the
device really cannot run the model in real time, NR switches itself to bypass and the panel
shows a red message. Triggers: average frame time above 95 % of the 10 ms hop for 1.5 s (the
first 20 frames after a reset are not counted), or 3 resyncs within 20 s. Re-enable NR (or pick
another model) to try again.

## CPU scheduling on Android

Android's energy-aware scheduler likes to keep a thread that works in short bursts on an
efficiency core at ~80 % load, which leaves no headroom even on fast tablets. The NR worker
(and the benchmark) therefore:

- runs with audio priority (nice −16),
- uses an ADPF performance hint session on Android 13+ (per-frame deadline 6 ms),
- with **Run NR on fast CPU cores** (default on), is pinned to the fastest CPU cluster
  (cores with at least 75 % of the highest maximum clock).

*Diagnostics* shows the applied settings and the CPU the thread last ran on.

## Default model

As in SDR#, the first model in alphabetical order is used until you pick one. With both
Ceva 8 kHz files in the folder this is `dpdfnet2_8khz`, which also runs in real time on
older devices. `dpdfnet8_8khz` (the network of SDR# *Communications*) needs a faster CPU.

## Inference runtime

Inference uses **ONNX Runtime** (C API, single thread: `intra_op_num_threads = 1`,
`inter_op_num_threads = 1`, sequential execution, no spinning).

- **Android:** `libonnxruntime.so` comes from the Maven package
  `com.microsoft.onnxruntime:onnxruntime-android:1.32.0` (see `android/app/build.gradle`)
  and is packaged as `lib/<abi>/libonnxruntime.so` in the APK. It requires Android 7.0
  (API 24), which is why the app's `minSdk` is 24. It adds about 36 MB (arm64) and 26 MB
  (armeabi-v7a) of uncompressed native code.
- **Desktop:** put `onnxruntime.dll` / `libonnxruntime.so` / `libonnxruntime.dylib`
  (version 1.16 or newer; 1.32 recommended) into the SDR++ root folder or next to the
  executable, or install it system-wide.

The module does **not** link against ONNX Runtime; it loads the library at runtime. If
loading fails (library missing, wrong ABI, too old), the module still loads and shows
the exact error at the top of its panel.

**Use XNNPACK backend** (panel checkbox) uses ONNX Runtime's XNNPACK execution provider,
also single-threaded. It is often faster on ARM; if it cannot be enabled, the plain CPU
provider is used and the reason is shown.

## Benchmark

*Benchmark* in the module panel:

| Setting | Meaning |
|---|---|
| Model | one model or *All models* (run one after another) |
| Input | white noise (about −26 dBFS) or digital silence, as STFT frames |
| Length | 500 / 1000 / 3000 model frames (5 / 10 / 30 s of audio) |
| Paced | on: one frame per hop (10 ms), as in real streaming, which is the realistic figure on phones because of CPU frequency scaling; off: frames back to back (pure compute) |

Results per model: load time, spectrum bins *F* and state size, average / median /
99th percentile / maximum time per frame, the same as % of the hop period (real time;
the maximum must stay well below 100 %), and the number of frames slower than the hop.
The first 50 frames are a warm-up and are not counted. *Copy results* puts a text summary
on the clipboard.

## Where to get a model

Models are **not** part of this repository and are **not** bundled in the APK.
Download one (or both) of the 8 kHz ONNX files from Ceva:

| File | Blocks | Params | Notes |
|---|---|---|---|
| `dpdfnet8_8khz.onnx` | 8 DPRNN | 3.56 M | same network as SDR# *Communications*, best quality |
| `dpdfnet2_8khz.onnx` | 2 DPRNN | 2.51 M | about 3× cheaper, for slower phones |

- Hugging Face: <https://huggingface.co/Ceva-IP/DPDFNet> (folder `onnx/`)
- GitHub: <https://github.com/ceva-ip/DPDFNet>

## Where to put it

| Platform | Default model folder |
|---|---|
| Android | `/storage/emulated/0/Download/sdrpp_models/` |
| Desktop | `<SDR++ root>/neural_nr_models/` |

The folder can be changed in the module panel (*Folder* field, then *Rescan models*).
All `*.onnx` files in it are listed, sorted by name; the name shown is the file name
without extension.

**Android:** create the folder `Download/sdrpp_models` with any file manager (or let
the browser save the downloaded `.onnx` into `Download` and move it there). SDR++ needs
the *All files access* permission (Android settings → Apps → SDR++ → Permissions), the
same one the Frequency Manager import/export uses. If the folder cannot be read, the
panel shows the exact error.

## Parameters

Same set as the SDR# plugin; stored per radio in `neural_nr_config.json`.

| Parameter | Range | Default | Description |
|---|---|---|---|
| **Enabled** | on/off | off | Turns NR on. NR runs only when a valid model is loaded; otherwise audio is bypassed. Toggling crossfades (30 ms), no clicks. |
| **Model** | `*.onnx` in the folder | first model | Network used for this radio. If the saved model is missing, the first one is used. |
| **Depth** | 0–100 dB, step 1 | 35 dB | Attenuation limit: maximum noise suppression. 0 dB = no suppression, 100 dB = full network output. The noisy signal is mixed back with `alpha = 10^(-Depth/20)`. |

Folder setting: *Folder* (model directory) and *Rescan models*.

The models work at 8 kHz, so the processed audio bandwidth is 4 kHz. They are
intended for voice (SSB, AM, NFM). Music and digital modes are not the target.

## Diagnostics

Below the parameters the panel shows the model file status and the engine status (loaded
model, backend, state size, whether the normalisation init values were found, load time,
or the error). The *Diagnostics* tree shows: chain link state, NR state (bypass / resetting /
warming up / active / fading out) and crossfade position, input and model sample rate,
latency, time per model frame (average/maximum) and load in % of real time, late frames,
buffer underruns and overruns, audio-thread block time and automatic chain re-links.
*Reset stats* zeroes the counters.

In RAW mode the radio unlinks all audio post-processing blocks. The module
re-links itself automatically once another mode is selected.

## Coexistence with noise_reduction_logmmse

The modules are independent and can be enabled together. Both append their block
to the end of the radio's audio chain. Running two denoisers in series usually
degrades speech, so normally enable only one of them per radio.

## Licenses

- **DPDFNet** (model architecture, weights, reference code): © Ceva, Apache License 2.0.
  See <https://github.com/ceva-ip/DPDFNet/blob/main/LICENSE>. When redistributing the
  model files, keep the Apache-2.0 license text and any NOTICE file shipped with them.
- **ONNX Runtime** (inference engine): © Microsoft, MIT License.
  See <https://github.com/microsoft/onnxruntime/blob/main/LICENSE>. The C API headers
  `src/onnxruntime_c_api.h`, `src/onnxruntime_ep_c_api.h` and `src/onnxruntime_error_code.h`
  are vendored unmodified from `onnxruntime-android-1.32.0.aar` (Maven Central) and keep
  their MIT copyright notice.
- This module: same license as SDR++ (GPL-3.0).
