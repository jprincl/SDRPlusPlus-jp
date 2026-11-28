# SDR++ jp (fork), is not the original bloat-free SDR software

## Spyserver VFO+FFT module:

The fork is to support Spyserver VFO+FFT - new module Spyserver VFO+FFT added to support this mode instead of FULL IQ Spyserver mode. Only portion of IQ around tuned frequency is streamed to save the internet bandwidth. You can set various values of IQ bandwidth.
Please, keep in mind there are still some bugs in this module!!! 

**Airspy HF+ Discovery - Measured network load with this module for various values of IQ Bandwith settings**

| IQ BANDWITH | UINT8 | INT16 | FLOAT32 |
| :---: | :---: | :---: | :---: |
| 912 kHz | 1.87 MB/s | 3.55 MB/s | more than 5 MB/s |
| 456 kHz | 983 kB/s | 1.87 MB/s | 3.55 MB/s |
| 228 kHz | 520 kB/s | 980 kB/s | 1.87 MB/s  |
| 114 kHz | 283 kB/s | 517 kB/s | 980 kB/s |
| 57 kHz | 165 kB/s | 283 kB/s | 517 kB/s |
| 28 kHz | 107 kB/s | 164 kB/s | 283 kB/s |
| 14 kHz | 80 kB/s | 105 kB/s | 164 kB/s |

Values measured for FFT bandwith 912 kHz.


<img width="315" height="600" alt="4ca1fad4-90d1-473a-b955-c98ff47551dd jpeg" src="https://github.com/user-attachments/assets/953482f8-f58f-4f57-9512-2d4f03a5483f" />


----------------------------------------------------------------------------------

## Frequency manager module and bookmark converter (SDR++ &harr; SDR#)

<img width="446" height="800" alt="1000435057" src="https://github.com/user-attachments/assets/631af0fd-ceef-4b75-88a1-72922437e8d4" />

Support export / import frequencies and groups on Android. It is necessary to allow Manage all files permission in Android settings for this application. Exported json (imported json) path: /storage/emulated/0/Download.

You can export all lists (groups), current list or selected bookmarks only (there is the multiselect option for select more items on Android)

Script located at `scripts/freqconv.py` converts frequency bookmarks between this fork's
frequency manager (JSON) and SDR#'s frequency manager (`frequencies.xml`),
in both directions. Handy if you have years of frequencies collected in
SDR# and want them on the tablet — or the other way round.

Python 3 only, no dependencies to install.

Usage:

```
# SDR#  ->  SDR++
python3 scripts/freqconv.py frequencies.xml -o bookmarks.json

# SDR++ ->  SDR#
python3 scripts/freqconv.py bookmarks.json -o frequencies.xml
```

The direction is detected from the input file. Force it with `--to-sdrpp`
or `--to-sdrsharp` if the detection ever gets it wrong, and add `-q` to
silence the summary.

SDR# keeps `frequencies.xml` in its own program folder, next to
`SDRSharp.exe`. Back it up before overwriting it.

#### Getting the result into SDR++

On desktop, use Import in the frequency manager and pick the file.

On Android there is no working file picker, so the frequency manager has a
**File** field instead — put the JSON somewhere reachable, e.g.
`/storage/emulated/0/Download/bookmarks.json`, type that path in and press
Import. This needs *All files access* granted to the app in Android
settings.

#### What is carried over

| SDR++ | SDR# |
| --- | --- |
| bookmark name | `Name` |
| list | `GroupName` |
| frequency | `Frequency` |
| bandwidth | `FilterBandwidth` |
| mode | `DetectorType` |
| notes | `Comment` |

Groups become lists and vice versa, so the structure survives the trip.
Demodulator names are identical in both programs (NFM, WFM, AM, DSB, USB,
CW, LSB, RAW), so modes map one to one.

#### What is not

Each program stores things the other has no field for, so a conversion is
lossy in both directions. Nothing is dropped silently — the summary printed
at the end says exactly what was lost and how many entries it affected.

* to SDR#: geo info, scheduling (start/end time, days of week)
* to SDR++: `IsScanned`, `IsFavourite`, `Shift`, `CenterFrequency`

Converting A &rarr; B &rarr; A therefore does not give back a byte-identical
file.

#### Duplicate names

SDR# is happy to store the same name many times in one group — a station
carried on several frequencies, for instance. SDR++ keys bookmarks by
name, so those have to be told apart: when a name occurs more than once
within a group, the frequency is appended to every copy of it.

```
SRR Radio România Actualități  ->  SRR Radio România Actualități (531 kHz)
                                   SRR Radio România Actualități (558 kHz)
```

Entries that cannot be converted at all — no frequency, or a demodulator
this fork does not have — are skipped and listed by name at the end rather
than being quietly lost.

--------------------------------------------------------------------------

## Radiosonde decoder module

Fixed crashing SDR++ when radiosonde decoding starts on Android.

<img width="639" height="800" alt="1000437445" src="https://github.com/user-attachments/assets/ea95a5f8-3cc9-4297-bafd-26be2dd1220e" />

--------------------------------------------------------------------------

## FT8/FT4/WSPR decoder module

<img width="700" height="570" alt="e27061ef-1ded-495a-82d5-f83c2e5f6ead" src="https://github.com/user-attachments/assets/1783208d-a163-47de-88d6-2330a481f9f9" />

Implemented FT8/FT4/WSPR decoder module from SwissKnifeEdition SDR++ (from F4JTV), added some improvements, when you provide your QTH square, it calculates and shows distance between squares for received messages.

--------------------------------------------------------------------------

## Weather Fax decoder module
Implemented Wefax decoder module from SwissKnifeEdition SDR++ (from F4JTV). Some changes were made to the code to work the module without issues in Android OS (the preview image does not disappear when SDR++ goes to the background and then returns to the foreground), and an issue was fixed where the preview image appeared to be slanted, but the saved image was not (the GL_UNPACK_ALIGNMENT variable was set to 1). 

<img width="1280" height="800" src="https://github.com/jprincl/SDRPlusPlus-jp/blob/ffe0d6a77078bc76084f21914b344a244e3aeba0/doc/pictures/wefax_module.jpg" />

---------------------------------------------------------------------------

## RTTY decoder module
Implemented RTTY decoder module from SwissKnifeEdition SDR++ (from F4JTV). Some changes were made to the code to work the module without issues in Android OS. Fixed crash SDR++ during disabling decoder with AFC turned on.

<img width="1280" height="800" src="https://github.com/jprincl/SDRPlusPlus-jp/blob/186a3436de65eb45c111f63e75f9cee5beaf8f4c/doc/pictures/rtty_decoder.jpg" />

---------------------------------------------------------------------------

## SSTV decoder module
Implemented SSTV decoder module from SwissKnifeEdition SDR++ (from F4JTV). Some changes were made to the code to work the module without issues in Android OS (the preview image does not disappear when SDR++ goes to the background and then returns to the foreground), and an issue was fixed where the preview image appeared to be slanted, but the saved image was not (the GL_UNPACK_ALIGNMENT variable was set to 1). Reset button now clears the preview of the previous transmission.

---------------------------------------------------------------------------

## Frequency Info module

Implemented a station-identification module inspired by the **ListenInfo** plugin for SDR#. Imports EiBi and Aoki shortwave/mediumwave schedule databases and shows, live on the waterfall and in a side panel, which station(s) should be on a given frequency right now — tap or click a label to tune, hold it to see full detail (target area, country, language, transmitter site, power). When several stations share a channel it ranks them by target area, or (for Aoki, which carries real transmitter coordinates) by distance from your own location on bands where that's actually predictive of what you'll hear. A separate browsable window lists the whole database with search. See [misc_modules/freq_info/README.md](misc_modules/freq_info/README.md) for setup and details.

Note: Best suited for desktop or a larger tablet — a phone screen gets noticeably cramped.

<img width="1280" height="800" src="https://github.com/jprincl/SDRPlusPlus-jp/blob/c73fe6e0a0fb76929ee6ea9f304e462a604393c6/doc/pictures/freq_info_module.jpeg">

---------------------------------------------------------------------------

## Neural Noise Reduction module (neural_nr)

Neural-network noise reduction for voice (SSB, AM, NFM), modelled on the SDR# plugin *Audio Neural Noise Reduction* with its *Communications* model. It uses the open **DPDFNet** models by Ceva (Apache-2.0) and runs on Android and desktop. The audio is processed at 8 kHz (4 kHz bandwidth). Latency is about 65 ms, and switching it on or off crossfades without clicks.

**What you need to do to use it:**

1. **Download a model**, one or both files from the `onnx/` folder at <https://huggingface.co/Ceva-IP/DPDFNet>:
   * `dpdfnet2_8khz.onnx`: lighter, runs in real time even on older phones and tablets.
   * `dpdfnet8_8khz.onnx`: the same network as SDR# *Communications*, best quality, needs a faster CPU.

   The models are not part of the app and have to be downloaded separately.
2. **Put it into the model folder:**
   * Android: `/storage/emulated/0/Download/sdrpp_models/`. Create the folder with any file manager. SDR++ needs the *All files access* permission (Android settings → Apps → SDR++ → Permissions).
   * Linux: `~/.config/sdrpp-jp/neural_nr_models/` (AppImage: `~/.config/sdrpp-jp-appimage/neural_nr_models/`).
   * Windows: `neural_nr_models` in the SDR++ root folder.
3. **ONNX Runtime** (the inference engine):
   * Android: already included in the APK, nothing to do. The app now requires Android 7.0 or newer.
   * Linux .deb and AppImage: already bundled, nothing to do.
   * Linux built from source without network access: install it from the distribution, e.g. Ubuntu 26.04: `sudo apt install libonnxruntime1.23`.
   * Windows / macOS: install ONNX Runtime 1.16 or newer, or put `onnxruntime.dll` / `libonnxruntime.dylib` into the SDR++ root folder.
4. **Activate it:** in *Module Manager* add an instance of `neural_nr`, if it is not there yet. Open its panel, press *Rescan models*, pick the *Model*, set *Depth* and tick *Enabled*.

**Parameters** (the same as in SDR#):

| Parameter | Default | Meaning |
| --- | --- | --- |
| Enabled | off | NR on/off for the radio |
| Model | first model by name | which `.onnx` network is used |
| Depth | 35 dB | maximum noise suppression: 0 dB = none, 100 dB = full network output |

The panel also has *Use XNNPACK backend*, an alternative inference backend that is often faster on ARM. On Android there is also *Run NR on fast CPU cores* (default on). If a model is too heavy for the device, the panel shows a yellow load warning. Switch to `dpdfnet2` or turn NR off.

The module is independent of `noise_reduction_logmmse`. Running both denoisers on the same radio at once usually makes speech worse, so enable only one of them.

See [misc_modules/neural_nr/README.md](misc_modules/neural_nr/README.md) for details and licenses.

---------------------------------------------------------------------------

**Please do not report bugs in this fork to original author.**

**Report bugs in this fork on this page, in ISSUES.** 

Please see [upstream project page](https://github.com/AlexandreRouma/SDRPlusPlus) for the basic list of its features.

## Thanks / Credits

Thanks and due respect to:
 
* Original author, Alexandre Rouma, for his great [work](https://github.com/AlexandreRouma/SDRPlusPlus). Due credits go to all contributors in the upstream project. 
* Hans Summers G0UPL [QRP Labs QMX Transceiver](https://qrp-labs.com/qmx).
* Lee Salzman for the [enet](https://github.com/lsalzman/enet) UDP networking library used for QMX streaming.
* Vojtech Bubnik (https://github.com/bubnikv/SDRPlusPlus-iak) for improvements original SDR++ (better UI for Android, frequency and band selector and many more)
* F4JTV (https://github.com/F4JTV/SDRPlusPlus_SwissKnifeEdition) for FT8, WEFAX, SSTV and RTTY decoder modules 
* Ceva (https://github.com/ceva-ip/DPDFNet) for the DPDFNet speech enhancement models (Apache-2.0) used by the Neural Noise Reduction module, and Microsoft for [ONNX Runtime](https://onnxruntime.ai) (MIT)

## Feedback

Found an issue? File an [issue](https://github.com/jprincl/SDRPlusPlus-jp/issues).

