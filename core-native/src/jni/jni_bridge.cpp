// AALC-Android — JNI bridge for NativeCoreBridge (RFC-001 §7).
//
// Contract (Kotlin side):
//   nativeCreate(resourceDir, callback)                -> handle
//   nativeStartLoop(handle, mode)                      -> Boolean
//   nativeStartTask(handle, taskId, configJson)         -> Boolean
//   nativeReleaseNodeDetector(handle)                   -> Boolean
//   nativeStopLoop(handle)
//   nativePushFrame(handle, rgbaBuffer, w, h, stride, ts) -> Boolean
//   nativeScanAnchors(handle, rgbaBuffer, w, h, stride)   -> JSON
//   nativeRunOcr(handle, rgbaBuffer, w, h, stride, rx, ry, rw, rh) -> JSON
//   nativeBenchmarkNodeDetector(handle, rgbaBuffer, w, h, stride)  -> JSON
//   nativeDestroy(handle)
//
// Modes: "observe" / "auto" drive the smoke engine. Every other accepted mode is
// a *task pipeline* (`aalc::TaskRunner`): "daily_enkephalin_dry" /
// "daily_enkephalin_live" map onto `daily_enkephalin` (+ dry-run), and
// "daily_exp" / "daily_thread" / "daily_rewards" / "mirror_dungeon" /
// "batch:id1,id2,..." are started through nativeStartTask's config JSON.
//
// Lifetime rules:
//  * One NativeCoreHandle owns the JavaVM pointer, a *global* reference to the
//    Kotlin callback object and cached jmethodIDs.
//  * nativePushFrame uses GetDirectBufferAddress and processes the pixels
//    synchronously => zero-copy: no buffer is retained after the call returns.
//  * Every callback attaches the calling thread (capture thread or the 50 ms
//    cadence ticker) as a daemon thread and detaches it again.

#if defined(__ANDROID__) || defined(AALC_WITH_JNI)

#include <jni.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#if defined(__ANDROID__)
#include <android/log.h>
#endif

#include "aalc/aalc_anchor_engine.hpp"
#include "aalc/aalc_task_runner.hpp"
#include "aalc/json_lite.hpp"
#include "aalc/ocr_engine.hpp"
#include "aalc/smoke_engine.hpp"

namespace {

constexpr const char* kTag = "aalc-core";
constexpr int64_t kTickIntervalMs = 50;

void nativeLog(int priority, const std::string& message) {
#if defined(__ANDROID__)
    __android_log_print(priority, kTag, "%s", message.c_str());
#else
    (void)priority;
    (void)message;
#endif
}

void clearPendingException(JNIEnv* env) {
    if (env != nullptr && env->ExceptionCheck()) {
        env->ExceptionDescribe();
        env->ExceptionClear();
    }
}

/// Cached callback metadata; one per native handle.
struct JniCallback {
    JavaVM* vm = nullptr;
    jobject callback = nullptr;  // global ref
    jmethodID onTap = nullptr;
    jmethodID onSwipe = nullptr;
    jmethodID onKeyEvent = nullptr;
    jmethodID onLaunchGame = nullptr;
    jmethodID onStateChanged = nullptr;
    jmethodID onLog = nullptr;
    jmethodID onError = nullptr;
};

/// Attach the current thread for the duration of one callback.
///
/// NDK headers declare the invocation-table entry as (JavaVM*, JNIEnv**,
/// void*) while desktop JDK headers use (JavaVM*, void**, void*). Casting the
/// entry to the JNIEnv** form works with both and is portable across ABIs.
inline jint attachCurrentThread(JavaVM* vm, JNIEnv** env, void* args) {
    using AttachCurrentThreadFn = jint (*)(JavaVM*, JNIEnv**, void*);
    return reinterpret_cast<AttachCurrentThreadFn>(
        vm->functions->AttachCurrentThread)(vm, env, args);
}

/// Detach the current thread (same signature caveat as attachCurrentThread).
inline jint detachCurrentThread(JavaVM* vm) {
    using DetachCurrentThreadFn = jint (*)(JavaVM*);
    return reinterpret_cast<DetachCurrentThreadFn>(
        vm->functions->DetachCurrentThread)(vm);
}

class JniEnvScope {
public:
    explicit JniEnvScope(const JniCallback& callback) : callback_(callback) {
        JNIEnv* env = nullptr;
        if (callback_.vm == nullptr) return;
        const jint state = callback_.vm->GetEnv(reinterpret_cast<void**>(&env),
                                                JNI_VERSION_1_6);
        if (state == JNI_EDETACHED) {
            if (attachCurrentThread(callback_.vm, &env, nullptr) != JNI_OK) {
                return;
            }
            attached_ = true;
            env->PushLocalFrame(32);
            local_frame_ = true;
        }
        env_ = env;
    }

    ~JniEnvScope() {
        if (env_ != nullptr && local_frame_) env_->PopLocalFrame(nullptr);
        if (attached_ && callback_.vm != nullptr) {
            detachCurrentThread(callback_.vm);
        }
    }

    [[nodiscard]] JNIEnv* env() const { return env_; }

private:
    const JniCallback& callback_;
    JNIEnv* env_ = nullptr;
    bool attached_ = false;
    bool local_frame_ = false;
};

jstring newString(JNIEnv* env, const std::string& value) {
    return env->NewStringUTF(value.c_str());
}

/// Kernel <-> Kotlin device bridge. Frames arrive via nativePushFrame, so
/// captureFrame() reports "not available" and taps/swipes call the Kotlin
/// callback which performs the actual privileged injection.
class JniDeviceBridge final : public aalc::IDeviceBridge {
public:
    explicit JniDeviceBridge(const JniCallback& callback) : callback_(callback) {}

    bool captureFrame(aalc::FrameView&) override { return false; }

    bool tap(int x, int y, int duration_ms) override {
        if (callback_.callback == nullptr || callback_.onTap == nullptr) return false;
        JniEnvScope scope(callback_);
        JNIEnv* env = scope.env();
        if (env == nullptr) return false;
        const jboolean accepted = env->CallBooleanMethod(
            callback_.callback, callback_.onTap, static_cast<jint>(x),
            static_cast<jint>(y), static_cast<jint>(duration_ms));
        const bool ok = env->ExceptionCheck() == JNI_FALSE && accepted == JNI_TRUE;
        clearPendingException(env);
        return ok;
    }

    bool swipe(int x1, int y1, int x2, int y2, int duration_ms) override {
        if (callback_.callback == nullptr || callback_.onSwipe == nullptr) return false;
        JniEnvScope scope(callback_);
        JNIEnv* env = scope.env();
        if (env == nullptr) return false;
        const jboolean accepted = env->CallBooleanMethod(
            callback_.callback, callback_.onSwipe, static_cast<jint>(x1),
            static_cast<jint>(y1), static_cast<jint>(x2), static_cast<jint>(y2),
            static_cast<jint>(duration_ms));
        const bool ok = env->ExceptionCheck() == JNI_FALSE && accepted == JNI_TRUE;
        clearPendingException(env);
        return ok;
    }

    /// Key injection (AALC's hotkeys: P / Enter / Esc / DPAD_UP). A callback
    /// object without `onKeyEvent` simply reports "not accepted" and every
    /// pipeline falls back to its touch path.
    bool keyEvent(int key_code) override {
        if (callback_.callback == nullptr || callback_.onKeyEvent == nullptr) {
            return false;
        }
        JniEnvScope scope(callback_);
        JNIEnv* env = scope.env();
        if (env == nullptr) return false;
        const jboolean accepted = env->CallBooleanMethod(
            callback_.callback, callback_.onKeyEvent, static_cast<jint>(key_code));
        const bool ok = env->ExceptionCheck() == JNI_FALSE && accepted == JNI_TRUE;
        clearPendingException(env);
        return ok;
    }

    /// Relaunches the game on the virtual display (stall recovery). A callback
    /// object without `onLaunchGame` reports "not accepted" so the core keeps
    /// its tap-only recovery ladder.
    bool launchGame(const std::string& package_name) override {
        if (callback_.callback == nullptr || callback_.onLaunchGame == nullptr) {
            return false;
        }
        JniEnvScope scope(callback_);
        JNIEnv* env = scope.env();
        if (env == nullptr) return false;
        jstring package_str = newString(env, package_name);
        if (package_str == nullptr) {
            clearPendingException(env);
            return false;
        }
        const jboolean accepted = env->CallBooleanMethod(
            callback_.callback, callback_.onLaunchGame, package_str);
        const bool ok = env->ExceptionCheck() == JNI_FALSE && accepted == JNI_TRUE;
        clearPendingException(env);
        env->DeleteLocalRef(package_str);
        return ok;
    }

private:
    const JniCallback& callback_;
};

class JniEventSink final : public aalc::IEventSink {
public:
    explicit JniEventSink(const JniCallback& callback) : callback_(callback) {}

    void onStateChanged(aalc::CoreState state, const std::string& detail) override {
        JniEnvScope scope(callback_);
        JNIEnv* env = scope.env();
        if (env == nullptr || callback_.callback == nullptr) return;
        jstring state_name = newString(env, aalc::stateName(state));
        jstring detail_str = newString(env, detail);
        env->CallVoidMethod(callback_.callback, callback_.onStateChanged,
                            state_name, detail_str);
        clearPendingException(env);
    }

    void onLog(aalc::LogLevel level, const std::string& tag,
               const std::string& message) override {
        JniEnvScope scope(callback_);
        JNIEnv* env = scope.env();
        if (env == nullptr || callback_.callback == nullptr) return;
        jstring tag_str = newString(env, tag);
        jstring message_str = newString(env, message);
        env->CallVoidMethod(callback_.callback, callback_.onLog,
                            static_cast<jint>(level), tag_str, message_str);
        clearPendingException(env);
    }

    void onError(aalc::ErrorCode code, const std::string& message,
                 bool recoverable) override {
        JniEnvScope scope(callback_);
        JNIEnv* env = scope.env();
        if (env == nullptr || callback_.callback == nullptr) return;
        jstring message_str = newString(env, message);
        env->CallVoidMethod(callback_.callback, callback_.onError,
                            static_cast<jint>(code), message_str,
                            static_cast<jboolean>(recoverable ? JNI_TRUE : JNI_FALSE));
        clearPendingException(env);
    }

    /// Task/batch progress reuses the Kotlin `onStateChanged` slot, so the app
    /// sees real `BATCH_PROGRESS` / `ALL_TASKS_DONE` state names.
    void onTaskProgress(const std::string& event,
                        const std::string& detail) override {
        JniEnvScope scope(callback_);
        JNIEnv* env = scope.env();
        if (env == nullptr || callback_.callback == nullptr) return;
        jstring event_str = newString(env, event);
        jstring detail_str = newString(env, detail);
        env->CallVoidMethod(callback_.callback, callback_.onStateChanged, event_str,
                            detail_str);
        clearPendingException(env);
    }

private:
    const JniCallback& callback_;
};

/// Owner of everything the native side keeps alive for one Kotlin handle.
struct NativeCoreHandle {
    NativeCoreHandle(JavaVM* java_vm, jobject kotlin_callback, std::string dir)
        : resource_dir(std::move(dir)), device(callback), sink(callback) {
        callback.vm = java_vm;
        callback.callback = kotlin_callback;
    }

    ~NativeCoreHandle() {
        stopTicker();
        engine.reset();
        ocr_engine.reset();
        task_runner.reset();
        anchor_engine.reset();
        if (callback.callback != nullptr && callback.vm != nullptr) {
            JNIEnv* env = nullptr;
            bool attached = false;
            if (callback.vm->GetEnv(reinterpret_cast<void**>(&env),
                                    JNI_VERSION_1_6) == JNI_EDETACHED) {
                if (attachCurrentThread(callback.vm, &env, nullptr) == JNI_OK) {
                    attached = true;
                }
            }
            if (env != nullptr) env->DeleteGlobalRef(callback.callback);
            if (attached) detachCurrentThread(callback.vm);
        }
    }

    void stopTicker() {
        ticker_stop.store(true);
        if (ticker.joinable()) {
            if (ticker.get_id() == std::this_thread::get_id()) return;
            ticker.join();
        }
    }

    void startTickerIfNeeded() {
        if (ticker.joinable()) return;
        ticker_stop.store(false);
        ticker = std::thread([this] {
            while (!ticker_stop.load()) {
                {
                    std::lock_guard<std::mutex> lock(ticker_mutex);
                    if (engine != nullptr) engine->tick();
                }
                std::this_thread::sleep_for(
                    std::chrono::milliseconds(kTickIntervalMs));
            }
        });
    }

    JniCallback callback;
    std::string resource_dir;
    JniDeviceBridge device;
    JniEventSink sink;
    std::unique_ptr<aalc::SmokeEngine> engine;
    std::unique_ptr<aalc::AnchorEngine> anchor_engine;
    std::unique_ptr<aalc::OcrEngine> ocr_engine;
    /// Independent executable task pipelines (see aalc/aalc_task_runner.hpp).
    std::unique_ptr<aalc::TaskRunner> task_runner;
    /// "observe" | "auto" | "daily_enkephalin_dry" | "daily_enkephalin_live" |
    /// "task" (the task runner owns the decisions)
    std::string mode = "auto";
    std::string active_task;
    bool anchor_assets_loaded = false;
    std::thread ticker;
    std::atomic<bool> ticker_stop{true};
    std::mutex ticker_mutex;
};

NativeCoreHandle* fromHandle(jlong handle) {
    return reinterpret_cast<NativeCoreHandle*>(static_cast<intptr_t>(handle));
}

/// Monotonic millisecond clock for one-shot frame timestamps (the anchor engine
/// keys its grayscale cache on it, so it must never repeat).
int64_t monoMillis() {
    using Clock = std::chrono::steady_clock;
    static const Clock::time_point origin = Clock::now();
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - origin)
        .count();
}

/// Validates a direct RGBA buffer and builds a FrameView over it.
bool makeFrameView(JNIEnv* env, jobject rgba_buffer, int width, int height,
                   int stride, int64_t timestamp_ms, aalc::FrameView& out,
                   std::string* error) {
    if (rgba_buffer == nullptr || width <= 0 || height <= 0) {
        if (error != nullptr) *error = "null buffer or non-positive dimensions";
        return false;
    }

    void* raw = env->GetDirectBufferAddress(rgba_buffer);
    if (raw == nullptr) {
        if (error != nullptr) *error = "buffer is not a direct ByteBuffer";
        return false;
    }

    // `stride` may arrive in pixels (Bitmap/Image convention) or bytes
    // (RawByteBuffer convention). Accept both, prefer bytes when unambiguous.
    int stride_bytes = stride;
    if (stride_bytes <= 0) {
        stride_bytes = width * 4;
    } else if (stride_bytes < width * 4) {
        stride_bytes *= 4;
    }

    const jlong capacity = env->GetDirectBufferCapacity(rgba_buffer);
    const jlong needed = static_cast<jlong>(stride_bytes) * (height - 1) +
                         static_cast<jlong>(width) * 4;
    if (capacity < needed) {
        if (error != nullptr) {
            *error = "buffer too small (capacity=" +
                     std::to_string(static_cast<long long>(capacity)) +
                     " needed=" + std::to_string(static_cast<long long>(needed)) +
                     " stride=" + std::to_string(stride_bytes) +
                     " width=" + std::to_string(width) +
                     " height=" + std::to_string(height) + ")";
        }
        return false;
    }

    out.rgba_data = static_cast<const uint8_t*>(raw);
    out.width = width;
    out.height = height;
    out.stride = stride_bytes;
    out.timestamp_ms = timestamp_ms;
    return true;
}

/// Loads `assets/anchors.json` once per handle; logs (and reports) failures.
bool ensureAnchorAssets(NativeCoreHandle& handle) {
    if (handle.anchor_engine == nullptr) return false;
    if (handle.anchor_assets_loaded) return true;
    std::string error;
    handle.anchor_assets_loaded = handle.anchor_engine->loadAssets(&error);
    if (handle.anchor_assets_loaded) {
        handle.sink.onLog(aalc::LogLevel::Info, "anchors",
                          "anchors.json loaded: " +
                              std::to_string(handle.anchor_engine->info().anchor_count) +
                              " anchors, base " +
                              std::to_string(handle.anchor_engine->info().base_width) + "x" +
                              std::to_string(handle.anchor_engine->info().base_height));
    } else {
        handle.sink.onLog(aalc::LogLevel::Warn, "anchors",
                          "anchors.json unavailable: " + error);
    }
    return handle.anchor_assets_loaded;
}

/// True for the AALC daily modes that bypass the smoke engine.
bool isDailyMode(const std::string& mode) {
    return mode == "daily_enkephalin_dry" || mode == "daily_enkephalin_live";
}

/// Reads a Java string into a std::string without leaking a local ref.
std::string jstringToStd(JNIEnv* env, jstring value) {
    std::string out;
    if (env == nullptr || value == nullptr) return out;
    const char* utf = env->GetStringUTFChars(value, nullptr);
    if (utf != nullptr) {
        out.assign(utf);
        env->ReleaseStringUTFChars(value, utf);
    }
    return out;
}

/// Starts `task_id` on the (lazily created) task runner of `handle`.
bool startTaskOnHandle(NativeCoreHandle& handle, const std::string& task_id,
                       const std::string& config_json) {
    if (handle.anchor_engine == nullptr) return false;
    ensureAnchorAssets(handle);

    if (handle.task_runner == nullptr) {
        handle.task_runner = std::make_unique<aalc::TaskRunner>(
            *handle.anchor_engine, handle.device, &handle.sink);
        handle.task_runner->setOcrEngine(handle.ocr_engine.get());
    } else {
        handle.task_runner->setOcrEngine(handle.ocr_engine.get());
    }

    // A task supersedes the smoke FSM (they both drive the same device).
    if (handle.engine != nullptr) handle.engine->stop();

    std::string error;
    if (!handle.task_runner->startWithJson(task_id, config_json, &error)) {
        handle.sink.onLog(aalc::LogLevel::Warn, "task",
                          "startTaskWithJson(" + task_id + ") refused: " + error);
        return false;
    }

    handle.mode = "task";
    handle.active_task = task_id;
    handle.startTickerIfNeeded();
    handle.sink.onLog(
        aalc::LogLevel::Info, "task",
        "start task=" + task_id + " batch=" +
            std::to_string(handle.task_runner->batchSize()) +
            (handle.task_runner->config().dry_run ? " (dry run)" : " (live)"));
    return true;
}

}  // namespace

// ---------------------------------------------------------------------------
// JNI entry points — names match io.github.aalc.android.core.NativeCoreBridge
// ---------------------------------------------------------------------------
extern "C" JNIEXPORT jlong JNICALL
Java_io_github_aalc_android_core_NativeCoreBridge_nativeCreate(
    JNIEnv* env, jobject /*thiz*/, jstring resourceDir, jobject bridgeCallback) {
    if (bridgeCallback == nullptr) {
        nativeLog(6, "nativeCreate: callback is null");
        return 0;
    }

    JavaVM* vm = nullptr;
    if (env->GetJavaVM(&vm) != JNI_OK || vm == nullptr) {
        nativeLog(6, "nativeCreate: no JavaVM");
        return 0;
    }

    std::string dir;
    if (resourceDir != nullptr) {
        const char* utf = env->GetStringUTFChars(resourceDir, nullptr);
        if (utf != nullptr) {
            dir.assign(utf);
            env->ReleaseStringUTFChars(resourceDir, utf);
        }
    }

    jobject global = env->NewGlobalRef(bridgeCallback);
    if (global == nullptr) {
        nativeLog(6, "nativeCreate: NewGlobalRef failed");
        return 0;
    }

    std::unique_ptr<NativeCoreHandle> handle;
    try {
        handle = std::make_unique<NativeCoreHandle>(vm, global, dir);
    } catch (...) {
        env->DeleteGlobalRef(global);
        return 0;
    }

    jclass callback_class = env->GetObjectClass(bridgeCallback);
    handle->callback.onTap = env->GetMethodID(callback_class, "onTap", "(III)Z");
    handle->callback.onSwipe =
        env->GetMethodID(callback_class, "onSwipe", "(IIIII)Z");
    handle->callback.onStateChanged =
        env->GetMethodID(callback_class, "onStateChanged",
                         "(Ljava/lang/String;Ljava/lang/String;)V");
    handle->callback.onLog = env->GetMethodID(
        callback_class, "onLog", "(ILjava/lang/String;Ljava/lang/String;)V");
    handle->callback.onError = env->GetMethodID(
        callback_class, "onError", "(ILjava/lang/String;Z)V");
    // Optional: older Kotlin callbacks have no key injection. A missing
    // `onKeyEvent` makes every pipeline fall back to its touch path, so it must
    // never invalidate the handle.
    handle->callback.onKeyEvent =
        env->GetMethodID(callback_class, "onKeyEvent", "(I)Z");
    if (env->ExceptionCheck() == JNI_TRUE) {
        clearPendingException(env);
        handle->callback.onKeyEvent = nullptr;
        nativeLog(5, "nativeCreate: onKeyEvent unavailable (touch fallbacks only)");
    }
    // Optional: `onLaunchGame` backs the stall-recovery relaunch. It has a
    // Kotlin-side default, so lookups normally succeed; a null ID (older
    // callback, lookup failure) keeps recovery tap-only — never a handle
    // failure.
    handle->callback.onLaunchGame =
        env->GetMethodID(callback_class, "onLaunchGame", "(Ljava/lang/String;)Z");
    if (env->ExceptionCheck() == JNI_TRUE) {
        clearPendingException(env);
        handle->callback.onLaunchGame = nullptr;
        nativeLog(5, "nativeCreate: onLaunchGame unavailable (no game relaunch)");
    }
    env->DeleteLocalRef(callback_class);

    if (env->ExceptionCheck() == JNI_TRUE) {
        clearPendingException(env);
        nativeLog(6, "nativeCreate: callback method lookup failed");
        return 0;
    }

    try {
        handle->engine = std::make_unique<aalc::SmokeEngine>(
            handle->device, handle->sink, aalc::EngineConfig{},
            aalc::buildDefaultAnchors());
        handle->anchor_engine = std::make_unique<aalc::AnchorEngine>(dir);
        handle->ocr_engine = std::make_unique<aalc::OcrEngine>(dir);
    } catch (...) {
        nativeLog(6, "nativeCreate: engine allocation failed");
        return 0;
    }

    nativeLog(4, ("nativeCreate: handle ready, resources=" + dir).c_str());
    return static_cast<jlong>(reinterpret_cast<intptr_t>(handle.release()));
}

extern "C" JNIEXPORT jboolean JNICALL
Java_io_github_aalc_android_core_NativeCoreBridge_nativeStartLoop(
    JNIEnv* /*env*/, jobject /*thiz*/, jlong handle_ptr, jstring mode) {
    NativeCoreHandle* handle = fromHandle(handle_ptr);
    if (handle == nullptr || handle->engine == nullptr) return JNI_FALSE;

    std::string mode_name = "auto";
    if (mode != nullptr) {
        JNIEnv* env = nullptr;
        handle->callback.vm->GetEnv(reinterpret_cast<void**>(&env),
                                    JNI_VERSION_1_6);
        if (env != nullptr) {
            const char* utf = env->GetStringUTFChars(mode, nullptr);
            if (utf != nullptr) {
                mode_name = utf;
                env->ReleaseStringUTFChars(mode, utf);
            }
        }
    }

    if (isDailyMode(mode_name)) {
        // Backwards compatibility: the two legacy daily modes are just the
        // `daily_enkephalin` task pipeline with a dry-run flag, so both entry
        // points share one implementation.
        std::string config_json =
            mode_name == "daily_enkephalin_dry" ? R"({"dry_run":true})" : R"({})";
        const bool started = startTaskOnHandle(*handle, "daily_enkephalin", config_json);
        handle->sink.onLog(
            aalc::LogLevel::Info, "engine",
            "start mode=" + mode_name +
                (mode_name == "daily_enkephalin_dry"
                     ? " (dry run: taps are planned only)"
                     : " (live: taps are injected)"));
        return started ? JNI_TRUE : JNI_FALSE;
    }

    if (mode_name == "observe" || mode_name == "auto") {
        // Bare S/W aliases keep driving the smoke FSM (100% backwards compatible).
        if (handle->task_runner != nullptr) handle->task_runner->stop();
        handle->mode = mode_name;
        const bool started = handle->engine->start(mode_name);
        if (started) handle->startTickerIfNeeded();
        return started ? JNI_TRUE : JNI_FALSE;
    }

    // Anything else is a task pipeline: `daily_exp`, `daily_thread`,
    // `daily_rewards`, `mirror_dungeon`, `observe`, `batch:...`.
    if (aalc::isKnownTaskId(mode_name) || mode_name.rfind("batch:", 0) == 0) {
        return startTaskOnHandle(*handle, mode_name, "{}") ? JNI_TRUE : JNI_FALSE;
    }

    handle->mode = mode_name;
    const bool started = handle->engine->start(mode_name);
    if (started) handle->startTickerIfNeeded();
    return started ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_io_github_aalc_android_core_NativeCoreBridge_nativeStopLoop(
    JNIEnv* /*env*/, jobject /*thiz*/, jlong handle_ptr) {
    NativeCoreHandle* handle = fromHandle(handle_ptr);
    if (handle == nullptr) return;
    if (handle->task_runner != nullptr) handle->task_runner->stop();
    if (handle->engine != nullptr) handle->engine->stop();
    handle->stopTicker();
}

extern "C" JNIEXPORT jboolean JNICALL
Java_io_github_aalc_android_core_NativeCoreBridge_nativePushFrame(
    JNIEnv* env, jobject /*thiz*/, jlong handle_ptr, jobject rgba_buffer,
    jint width, jint height, jint stride, jlong timestamp_ms) {
    NativeCoreHandle* handle = fromHandle(handle_ptr);
    if (handle == nullptr || handle->engine == nullptr) return JNI_FALSE;

    aalc::FrameView frame;
    std::string error;
    if (!makeFrameView(env, rgba_buffer, width, height, stride, timestamp_ms,
                       frame, &error)) {
        nativeLog(6, "nativePushFrame: " + error);
        return JNI_FALSE;
    }

    if (handle->task_runner != nullptr && handle->task_runner->running()) {
        // One task decision per frame; taps/swipes/keys are injected synchronously
        // through the Kotlin callback (real InputManager on the shell UID).
        std::lock_guard<std::mutex> lock(handle->ticker_mutex);
        const aalc::TaskStep decision = handle->task_runner->step(frame);
        const std::string json = decision.toJson();
        handle->sink.onLog(
            decision.outcome == aalc::TaskOutcome::Failed ? aalc::LogLevel::Warn
                                                          : aalc::LogLevel::Info,
            "task", json);
        return JNI_TRUE;
    }

    if (isDailyMode(handle->mode)) {
        aalc::AnchorEngine* anchor_engine = handle->anchor_engine.get();
        if (anchor_engine == nullptr) return JNI_FALSE;
        if (!handle->anchor_assets_loaded) ensureAnchorAssets(*handle);

        // Legacy direct anchor path (no task runner): one daily step per frame.
        const bool dry_run = handle->mode == "daily_enkephalin_dry";
        std::lock_guard<std::mutex> lock(handle->ticker_mutex);
        const std::string step =
            anchor_engine->runDailyEnkephalinStep(frame, handle->device, dry_run);
        handle->sink.onLog(aalc::LogLevel::Info, "daily", step);
        return JNI_TRUE;
    }

    std::lock_guard<std::mutex> lock(handle->ticker_mutex);
    return handle->engine->pushFrame(frame) ? JNI_TRUE : JNI_FALSE;
}

// ---------------------------------------------------------------------------
// One-shot vision queries (M3): AALC anchors, RapidOCR, MD node detector
//
// Each call takes one direct RGBA buffer, answers with a JSON string and never
// retains the pixels. The daemon drives them from binder threads, which is safe
// because every engine serialises internally.
// ---------------------------------------------------------------------------

extern "C" JNIEXPORT jstring JNICALL
Java_io_github_aalc_android_core_NativeCoreBridge_nativeScanAnchors(
    JNIEnv* env, jobject /*thiz*/, jlong handle_ptr, jobject rgba_buffer,
    jint width, jint height, jint stride) {
    NativeCoreHandle* handle = fromHandle(handle_ptr);
    if (handle == nullptr || handle->anchor_engine == nullptr) {
        return newString(env, "{\"ok\":false,\"error\":\"no native handle\"}");
    }
    ensureAnchorAssets(*handle);

    aalc::FrameView frame;
    std::string error;
    if (!makeFrameView(env, rgba_buffer, width, height, stride, monoMillis(), frame,
                       &error)) {
        nativeLog(6, "nativeScanAnchors: " + error);
        return newString(env, "{\"ok\":false,\"error\":" +
                                 aalc::jsonlite::quote(error) + "}");
    }
    return newString(env, handle->anchor_engine->scanKnownAnchors(frame));
}

extern "C" JNIEXPORT jstring JNICALL
Java_io_github_aalc_android_core_NativeCoreBridge_nativeRunOcr(
    JNIEnv* env, jobject /*thiz*/, jlong handle_ptr, jobject rgba_buffer,
    jint width, jint height, jint stride, jint roi_x, jint roi_y, jint roi_w,
    jint roi_h) {
    NativeCoreHandle* handle = fromHandle(handle_ptr);
    if (handle == nullptr || handle->ocr_engine == nullptr) {
        return newString(env, "{\"ok\":false,\"error\":\"no native handle\"}");
    }

    aalc::FrameView frame;
    std::string error;
    if (!makeFrameView(env, rgba_buffer, width, height, stride, monoMillis(), frame,
                       &error)) {
        nativeLog(6, "nativeRunOcr: " + error);
        return newString(env, "{\"ok\":false,\"error\":" +
                                 aalc::jsonlite::quote(error) + "}");
    }
    return newString(env, handle->ocr_engine->runOcr(frame, roi_x, roi_y, roi_w,
                                                    roi_h));
}

extern "C" JNIEXPORT jstring JNICALL
Java_io_github_aalc_android_core_NativeCoreBridge_nativeBenchmarkNodeDetector(
    JNIEnv* env, jobject /*thiz*/, jlong handle_ptr, jobject rgba_buffer,
    jint width, jint height, jint stride) {
    NativeCoreHandle* handle = fromHandle(handle_ptr);
    if (handle == nullptr || handle->ocr_engine == nullptr) {
        return newString(env, "{\"ok\":false,\"error\":\"no native handle\"}");
    }

    aalc::FrameView frame;
    std::string error;
    if (!makeFrameView(env, rgba_buffer, width, height, stride, monoMillis(), frame,
                       &error)) {
        nativeLog(6, "nativeBenchmarkNodeDetector: " + error);
        return newString(env, "{\"ok\":false,\"error\":" +
                                 aalc::jsonlite::quote(error) + "}");
    }
    // A diagnostic benchmark must not pin `best.onnx` + its ORT arena in the
    // daemon (RFC-001 keeps RSS <= 250 MB): the session is released as soon as
    // the answer is ready.
    handle->ocr_engine->setReleaseNodeDetectorAfterBenchmark(true);
    return newString(env, handle->ocr_engine->benchmarkNodeDetector(frame));
}

extern "C" JNIEXPORT jboolean JNICALL
Java_io_github_aalc_android_core_NativeCoreBridge_nativeStartTask(
    JNIEnv* env, jobject /*thiz*/, jlong handle_ptr, jstring task_id,
    jstring config_json) {
    NativeCoreHandle* handle = fromHandle(handle_ptr);
    if (handle == nullptr || handle->anchor_engine == nullptr) return JNI_FALSE;

    const std::string task = jstringToStd(env, task_id);
    const std::string config = jstringToStd(env, config_json);
    if (task.empty()) {
        nativeLog(5, "nativeStartTask: empty task id");
        return JNI_FALSE;
    }
    return startTaskOnHandle(*handle, task, config) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_io_github_aalc_android_core_NativeCoreBridge_nativeReleaseNodeDetector(
    JNIEnv* /*env*/, jobject /*thiz*/, jlong handle_ptr) {
    NativeCoreHandle* handle = fromHandle(handle_ptr);
    if (handle == nullptr || handle->ocr_engine == nullptr) return JNI_FALSE;
    const bool released = handle->ocr_engine->releaseNodeDetector();
    if (released) {
        handle->sink.onLog(aalc::LogLevel::Info, "ocr",
                           "best.onnx session released (map page left)");
    }
    return released ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_io_github_aalc_android_core_NativeCoreBridge_nativeDestroy(
    JNIEnv* /*env*/, jobject /*thiz*/, jlong handle_ptr) {
    NativeCoreHandle* handle = fromHandle(handle_ptr);
    if (handle == nullptr) return;
    handle->stopTicker();
    if (handle->task_runner != nullptr) handle->task_runner->stop();
    if (handle->engine != nullptr) handle->engine->stop();
    delete handle;
}

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* /*vm*/, void* /*reserved*/) {
    return JNI_VERSION_1_6;
}

#endif  // defined(__ANDROID__) || defined(AALC_WITH_JNI)
