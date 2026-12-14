// AALC-Android — native core device contract (RFC-001 §4).
//
// This header is the C++20 mirror of the IPC/JNI "device bridge" boundary:
// the core never touches Android APIs directly. It asks an IDeviceBridge for
// frames / taps / swipes and reports progress to an IEventSink.
//
// Keep this header allocation-free and platform-free: it is included by both
// the Android JNI build and the host (MinGW / Linux) test builds.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace aalc {

/// One RGBA8888 frame as captured by the daemon.
///
/// `stride` is the byte distance between two rows (>= width * 4).
/// `rgba_data` stays owned by the caller and is only valid during the call that
/// received it — the core never stores a FrameView across frames.
struct FrameView {
    const uint8_t* rgba_data = nullptr;
    int width = 0;
    int height = 0;
    int stride = 0;
    int64_t timestamp_ms = 0;

    [[nodiscard]] constexpr bool valid() const noexcept {
        return rgba_data != nullptr && width > 0 && height > 0 &&
               stride >= width * 4;
    }

    [[nodiscard]] constexpr const uint8_t* pixel(int x, int y) const noexcept {
        return rgba_data + static_cast<std::ptrdiff_t>(y) * stride +
               static_cast<std::ptrdiff_t>(x) * 4;
    }
};

/// Log levels are stable integers because they cross the JNI boundary.
enum class LogLevel : int {
    Trace = 0,
    Debug = 1,
    Info = 2,
    Warn = 3,
    Error = 4,
};

/// Stable error codes reported through IEventSink::onError.
enum class ErrorCode : int {
    None = 0,
    CaptureLost = 1,
    InvalidFrame = 2,
    JniFailure = 3,
    BridgeTimeout = 4,
    StateViolation = 5,
    Internal = 6,
};

/// The minimal runnable climbing state machine (RFC-001 §5).
enum class CoreState : int {
    Idle = 0,
    CheckGuard = 1,
    CombatWinrate = 2,
    CombatStart = 3,
    WaitResult = 4,
    ReconnectRecovery = 5,
};

[[nodiscard]] inline constexpr const char* stateName(CoreState state) noexcept {
    switch (state) {
        case CoreState::Idle: return "IDLE";
        case CoreState::CheckGuard: return "CHECK_GUARD";
        case CoreState::CombatWinrate: return "COMBAT_WINRATE";
        case CoreState::CombatStart: return "COMBAT_START";
        case CoreState::WaitResult: return "WAIT_RESULT";
        case CoreState::ReconnectRecovery: return "RECONNECT_RECOVERY";
    }
    return "IDLE";
}

[[nodiscard]] inline constexpr const char* errorName(ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::None: return "NONE";
        case ErrorCode::CaptureLost: return "CAPTURE_LOST";
        case ErrorCode::InvalidFrame: return "INVALID_FRAME";
        case ErrorCode::JniFailure: return "JNI_FAILURE";
        case ErrorCode::BridgeTimeout: return "BRIDGE_TIMEOUT";
        case ErrorCode::StateViolation: return "STATE_VIOLATION";
        case ErrorCode::Internal: return "INTERNAL";
    }
    return "INTERNAL";
}

/// Android `KeyEvent.KEYCODE_*` values the task runner injects onto the virtual
/// display (upstream AALC's "hotkey" shortcuts). Stable integers because they
/// cross the JNI / binder boundary.
namespace keys {
inline constexpr int kP = 44;        ///< KEYCODE_P   - win-rate / auto combat
inline constexpr int kEnter = 66;    ///< KEYCODE_ENTER
inline constexpr int kEscape = 111;  ///< KEYCODE_ESCAPE - back / close dialog
inline constexpr int kDpadUp = 19;   ///< KEYCODE_DPAD_UP   - mirror map cursor up
inline constexpr int kDpadDown = 20; ///< KEYCODE_DPAD_DOWN - mirror map cursor down
}  // namespace keys

/// Outbound notifications. Implementations must be cheap and non-blocking:
/// on Android these hop onto the Kotlin callback object, on the host they write
/// to stdout / a recording sink.
class IEventSink {
public:
    virtual ~IEventSink() = default;

    virtual void onStateChanged(CoreState state, const std::string& detail) = 0;
    virtual void onLog(LogLevel level, const std::string& tag,
                       const std::string& message) = 0;
    virtual void onError(ErrorCode code, const std::string& message,
                         bool recoverable) = 0;

    /// Higher-level task/batch progress, e.g. "TASK_START", "BATCH_PROGRESS",
    /// "ALL_TASKS_DONE". Default: no-op, so a sink that only knows the smoke FSM
    /// keeps working unchanged.
    virtual void onTaskProgress(const std::string& /*event*/, 
                                const std::string& /*detail*/) {}
};

/// The only way the core is allowed to affect the device.
///
/// `tap`/`swipe` return false when the Android side rejected the request
/// (shell not ready, wrong display, ...). The engine treats that as a
/// recoverable bridge timeout.
class IDeviceBridge {
public:
    virtual ~IDeviceBridge() = default;

    virtual bool captureFrame(FrameView& out) = 0;
    virtual bool tap(int x, int y, int duration_ms) = 0;
    virtual bool swipe(int x1, int y1, int x2, int y2, int duration_ms) = 0;

    /// Injects one key event (an `aalc::keys::*` value) onto the virtual display.
    ///
    /// The default implementation refuses, so a bridge that only knows how to
    /// touch keeps compiling and every engine transparently falls back to the
    /// touch path (AALC does the same with its P/Enter/Esc hotkeys).
    virtual bool keyEvent(int /*key_code*/) { return false; }

    /// Asks Android to (re)launch `package_name` on the virtual display.
    ///
    /// Used by the stall-recovery ladder: when the game is no longer the
    /// foreground app (crash, ANR kill, user exit), the core relaunches it
    /// instead of only re-tapping a dead screen. The default implementation
    /// refuses, so host/mock bridges written against the touch/key contract
    /// keep compiling unchanged.
    virtual bool launchGame(const std::string& package_name) {
        (void)package_name;
        return false;
    }
};

}  // namespace aalc
