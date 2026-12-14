# `:core-native` — AALC-Android native core (MVP vertical slice)

Minimal **runnable** C++20 vertical slice for RFC-001: real frame gating, real
ROI template matching, a real state machine with jittered taps, and a host
benchmark that proves the per-frame budget. No YAML/asset pipeline, no
OpenCV/ONNX requirement, no mirror-dungeon brain yet.

```
core-native/
├── CMakeLists.txt                 dual-target: Android JNI .so + host tests
├── build.gradle.kts              AGP library, CMake 3.22.1, arm64-v8a + x86_64
├── include/aalc/
│   ├── device_bridge.hpp         FrameView / IDeviceBridge / IEventSink / CoreState
│   ├── vision.hpp                FrameDiffFilter, TemplateMatcher, HSV guard
│   └── smoke_engine.hpp          anchors, EngineConfig, Telemetry, SmokeEngine
├── src/
│   ├── vision.cpp                160x90 luma grid, integral image, normalised SAD
│   ├── smoke_engine.cpp          IDLE→CHECK_GUARD→…→RECONNECT_RECOVERY
│   └── jni/jni_bridge.cpp        exact NativeCoreBridge JNI surface
├── tests/
│   ├── smoke_demo.cpp            full walkthrough + 20x frame benchmark
│   ├── unit_tests.cpp            CTest suite (dependency free)
│   └── synthetic_scene.hpp       host-only 1280x720 RGBA scene builder
└── src/main/java/io/github/aalc/android/core/
    ├── NativeCoreBridge.kt       object with 5 external funs
    └── NativeDeviceBridgeCallback.kt
```

## Host build & verification (no Android SDK needed)

Verified on Windows with MSYS2 UCRT64 g++ 15.2.0, CMake 4.1.1, Ninja 1.12.0:

```bash
PATH="/c/msys64/ucrt64/bin:$PATH" cmake -S . -B build -G Ninja \
  -DCMAKE_MAKE_PROGRAM=C:/Strawberry/c/bin/ninja.exe \
  -DCMAKE_CXX_COMPILER=C:/msys64/ucrt64/bin/g++.exe \
  -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
./build/aalc_smoke_demo.exe      # human readable numbers
```

`-DCMAKE_CXX_STANDARD=20`, `-DCMAKE_BUILD_TYPE` defaults to `Release` for
single-config generators. `AALC_BUILD_TESTS=ON` by default on host, always OFF
for Android.

## Measured numbers (Release, 1280x720 RGBA, 20 iterations)

| stage                                             | avg     | max     |
|---------------------------------------------------|---------|---------|
| frame diff gate (921 600 px → 160x90 luma)        | 0.056 ms| 0.065 ms|
| 2 ROI-scoped template matches                     | 0.004 ms| 0.005 ms|
| full-grid (160x90) worst-case template search     | 0.266 ms| 0.275 ms|
| **whole pipeline per frame (diff + 2 ROI matches)** | **0.058 ms** | 0.064 ms |

`~17 000 frames/s`, i.e. **0.2 %** of the RFC-001 30 ms per-frame red line. The
static-frame skip (`FrameDiffFilter`) is ~0.056 ms, well inside its < 1 ms gate.

State-machine walkthrough (synthetic 1280x720 scenes):

```
CHECK_GUARD -> COMBAT_WINRATE -> COMBAT_START -> WAIT_RESULT
            -> COMBAT_WINRATE -> COMBAT_START -> WAIT_RESULT
            -> RECONNECT_RECOVERY -> CHECK_GUARD -> IDLE
frames: pushed=20 processed=9 skipped_static=11 | taps=6 rounds=1
```

Every tap lands within ±3..5 px of the anchor centre (asserted per axis), tap
duration 60 ms, cadence 300 ms in active states and 1200 ms in `WAIT_RESULT`.

## Android

```bash
./gradlew :core-native:assembleRelease
```

- `namespace = io.github.aalc.android.core`
- CMake 3.22.1, C++20, ABIs `arm64-v8a` + `x86_64` only
- builds `libaalc_core.so`, links `log`, exports only the JNI entry points
  (`CXX_VISIBILITY_PRESET hidden`)

JNI surface is exactly:

```kotlin
nativeCreate(resourceDir, callback): Long
nativeStartLoop(handle, mode): Boolean
nativeStopLoop(handle)
nativePushFrame(handle, rgbaBuffer: ByteBuffer, width, height, stride, timestampMs): Boolean
nativeDestroy(handle)
```

`nativePushFrame` reads the direct `ByteBuffer` with
`GetDirectBufferAddress` and processes it synchronously — **zero copy**, no
buffer retained after the call. Callback threads are attached/detached as
daemon threads and the callback object is held as a `GlobalRef`.

`mode` is `"auto"`/`"push"` (execute jittered taps) or `"observe"` (match and
log only, never inject input — useful for dry runs on a real device).

## Optional acceleration hooks (never required to build)

```bash
cmake -S . -B build -DAALC_OPENCV_DIR=/path/to/opencv ...   # AALC_WITH_OPENCV
cmake -S . -B build -DAALC_ONNXRUNTIME_DIR=/path/to/ort ... # AALC_WITH_ONNXRUNTIME
```

- `AALC_WITH_OPENCV` switches `TemplateMatcher` to `cv::matchTemplate`
  (`TM_CCOEFF_NORMED`) while keeping the same ROI/threshold contract.
- `AALC_ONNXRUNTIME_DIR` only publishes the `AALC_WITH_ONNXRUNTIME`
  definition/include/lib for the future screen-understanding model. The core
  builds and tests without either dependency.

## Design notes

- **Two coordinate spaces, spelled out**: `Rect` is device pixels, `GridRect`
  is luma cells. Anchors are declared in grid cells and converted once.
- **Brightness-compensated normalised SAD**: the candidate window mean is
  subtracted via the integral image, then SAD is divided by the template's
  own mean absolute deviation. A featureless patch therefore scores ~0 instead
  of the misleading ~0.8 that raw SAD gives — that is what stops grey loading
  screens from being mistaken for anchors.
- **HSV ratio guard**: coloured anchors must occupy ≥ 20 % of a hue band in a
  capped disc (radius ≤ 56 px). Grey anchors disable the check.
- **The engine is thread-free**: all transitions happen inside
  `pushFrame()`/`tick()`. Android drives it from the capture thread plus a
  50 ms cadence ticker, which keeps the host tests deterministic.
- **Telemetry**: frame/match latency, skipped-static count, transitions, rounds,
  recommended cadence — surfaced through `SmokeEngine::telemetry()`.
