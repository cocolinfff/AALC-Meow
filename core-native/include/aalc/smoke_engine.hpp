// AALC-Android — minimal runnable climbing state machine (RFC-001 §5).
//
// IDLE -> CHECK_GUARD -> COMBAT_WINRATE -> COMBAT_START -> WAIT_RESULT
//                                     \-> RECONNECT_RECOVERY -> CHECK_GUARD
//
// Design notes:
//  * The engine is thread-free and synchronous: every state change happens
//    inside pushFrame()/tick(), which makes it deterministic and testable.
//    Android drives it from the JNI layer (capture thread + a 50 ms ticker).
//  * Cadence is *recommended*, not enforced: idle/active states ask for 300 ms
//    polling, WAIT_RESULT asks for 1200 ms (combat takes seconds).
//  * Taps are jittered by +-3..5 px per axis so the input looks human while
//    staying inside a single 48 dp touch target.

#pragma once

#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include "aalc/device_bridge.hpp"
#include "aalc/vision.hpp"

namespace aalc {

/// One anchor (template + where it may appear + what a successful match means).
struct AnchorSpec {
    std::string name;
    CoreState state = CoreState::Idle;  ///< state that consults this anchor
    GridRect expected;                  ///< where the sprite normally sits
    GridRect search;                    ///< search window (grid cells)
    LumaTemplate tmpl;
    float threshold = 0.80f;
    PatternSprite sprite;               ///< kept so host scenes can paint it
    PaintColor paint;
    int tap_dx = 0;
    int tap_dy = 0;
    int tap_duration_ms = 60;
    HsvSpec color;                      ///< disabled for grey anchors

    /// Device-space centre of the matched sprite (the tap target before jitter).
    [[nodiscard]] int tapCenterX(int frame_width) const noexcept;
    [[nodiscard]] int tapCenterY(int frame_height) const noexcept;
};

/// Built-in anchor set for the MVP slice (synthetic, no image assets required).
[[nodiscard]] std::vector<AnchorSpec> buildDefaultAnchors();

struct EngineConfig {
    int jitter_px_min = 3;
    int jitter_px_max = 5;
    int active_cadence_ms = 300;
    int combat_wait_cadence_ms = 1200;
    int idle_cadence_ms = 1200;
    uint32_t frame_diff_threshold = 2;
    int max_static_frames = 60;
    int max_invalid_frames = 8;
    int tap_duration_ms = 60;
    int bridge_timeout_ms = 8000;
    uint64_t seed = 0xA1C0DE5EEDULL;
    bool dry_run = false;
};

struct TapRecord {
    CoreState state = CoreState::Idle;
    std::string anchor;
    int x = 0;
    int y = 0;
    int duration_ms = 0;
};

/// Per-frame telemetry, surfaced to the host demo and (later) to the daemon.
struct Telemetry {
    uint64_t frames_pushed = 0;
    uint64_t frames_processed = 0;
    uint64_t frames_skipped_static = 0;
    uint64_t frames_invalid = 0;
    uint64_t taps = 0;
    uint64_t swipes = 0;
    uint64_t state_transitions = 0;
    uint64_t rounds_completed = 0;
    int cadence_ms = 300;
    float last_mean_abs_diff = 0.0f;
    double last_frame_ms = 0.0;
    double avg_frame_ms = 0.0;
    double max_frame_ms = 0.0;
    double last_match_ms = 0.0;
    double avg_match_ms = 0.0;
    double max_match_ms = 0.0;
};

class SmokeEngine {
public:
    SmokeEngine(IDeviceBridge& bridge, IEventSink& sink,
                EngineConfig config = EngineConfig{},
                std::vector<AnchorSpec> anchors = buildDefaultAnchors());
    ~SmokeEngine();

    SmokeEngine(const SmokeEngine&) = delete;
    SmokeEngine& operator=(const SmokeEngine&) = delete;

    /// mode: "auto" (taps for real), "observe" (match + log, never tap),
    /// "push" (frames arrive via pushFrame; identical to "auto").
    bool start(const std::string& mode = "auto");
    void stop();
    [[nodiscard]] bool running() const;

    /// Feed one captured frame. Returns false only when not running or the
    /// frame is unusable; unchanged frames still return true (they were skipped).
    bool pushFrame(const FrameView& frame);

    /// Cadence/timeout tick. Android calls this every ~50 ms from nativeStartLoop.
    void tick();

    [[nodiscard]] CoreState state() const;
    [[nodiscard]] int cadenceMs() const;
    [[nodiscard]] Telemetry telemetry() const;
    [[nodiscard]] std::vector<TapRecord> tapLog() const;
    [[nodiscard]] std::vector<AnchorSpec> anchors() const;

private:
    struct AnchorHit {
        const AnchorSpec* spec = nullptr;
        MatchResult match;
    };

    [[nodiscard]] std::optional<AnchorHit> findUnlocked(const FrameView& frame,
                                                        const char* name);
    [[nodiscard]] std::optional<AnchorHit> findForStateUnlocked(
        const FrameView& frame, CoreState state);
    void processFrameUnlocked(const FrameView& frame);
    void transitionUnlocked(CoreState next, std::string detail);
    void emitErrorUnlocked(ErrorCode code, std::string message, bool recoverable);
    void emitLogUnlocked(LogLevel level, std::string tag, std::string message);
    bool tapAnchorUnlocked(const AnchorHit& hit);
    [[nodiscard]] int nextJitterUnlocked();
    void updateMatchTimingUnlocked(double ms);
    [[nodiscard]] int64_t nowMillis() const noexcept;
    [[nodiscard]] bool tryRecoverUnlocked(const FrameView& frame);
    [[nodiscard]] int cadenceForStateUnlocked(CoreState state) const;

    IDeviceBridge& bridge_;
    IEventSink& sink_;
    EngineConfig config_;
    std::vector<AnchorSpec> anchors_;
    std::vector<TemplateMatcher> matchers_;

    mutable std::mutex mutex_;
    FrameDiffFilter diff_;
    LumaFrame luma_;
    std::mt19937_64 rng_;

    CoreState state_ = CoreState::Idle;
    bool running_ = false;
    bool dry_run_ = false;
    int static_run_ = 0;
    int invalid_run_ = 0;
    int64_t last_push_ms_ = 0;
    bool timeout_reported_ = false;
    Telemetry telemetry_{};
    std::deque<TapRecord> tap_log_;
};

}  // namespace aalc
