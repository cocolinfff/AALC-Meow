// AALC-Android — the independent, executable task pipelines (RFC-001 §6.4).
//
// One [TaskRunner] drives one `taskId` per run, one decision per pushed frame:
//
//   daily_enkephalin      upstream `ENKEPHALIN->MODULE` ladder (stops on DONE)
//   daily_enkephalin_dry  the same ladder with every tap planned, not injected
//   daily_exp             upstream `EXP_luxcavation`
//   daily_thread          upstream `thread_luxcavation`
//   daily_rewards         upstream `get_prize` (mail + pass)
//   mirror_dungeon        upstream `Mirror.run()` priority reaction ladder V1
//   batch:<id,id,...>     those tasks, strictly in order
//
// Every pipeline shares the same three protections:
//
//   * a global exception guard (`base/connecting_assets` waits, the recoverable
//     dialogs - retry / update / renew / notification - are tapped away),
//   * a monotonic `tap_cooldown_ms` gate (default 750 ms) plus the per-action
//     settle time the UI needs (600 ms after "all in", 900 ms after opening the
//     enkephalin module, ...), which is what killed the infinite-tap loop,
//   * a stall watchdog (`stall_timeout_sec`): if nothing progressed for that
//     long the task fails loudly instead of tapping the same pixel forever.
//
// Inputs go through IDeviceBridge only: taps, swipes and `keyEvent` (AALC's
// P / Enter / Esc / DPAD hotkeys) all land on the virtual display.

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "aalc/aalc_anchor_engine.hpp"
#include "aalc/device_bridge.hpp"
#include "aalc/ocr_engine.hpp"
#include "aalc/task_flow.hpp"

namespace aalc {

/// Result of one frame's worth of work.
enum class TaskOutcome {
    Working = 0,  ///< more frames are needed
    Done = 1,     ///< the task (or the whole batch) completed
    Failed = 2,   ///< unrecoverable: stall timeout / unknown task id
};

[[nodiscard]] inline constexpr const char* taskOutcomeName(TaskOutcome outcome) noexcept {
    switch (outcome) {
        case TaskOutcome::Working: return "working";
        case TaskOutcome::Done: return "done";
        case TaskOutcome::Failed: return "failed";
    }
    return "working";
}

/// One decision + the input that followed it (or "" for a pure observation).
struct TaskStep {
    TaskOutcome outcome = TaskOutcome::Working;
    std::string task;     ///< active task id (e.g. "daily_exp")
    std::string state;    ///< pipeline stage, e.g. "OPEN_DRIVE"
    std::string action;   ///< tap | key | swipe | wait | done | idle | error
    std::string anchor;   ///< manifest id that drove the decision
    std::string message;
    int x = 0;
    int y = 0;
    /// Swipe destination (x2/y2); `x`,`y` are the swipe origin for "swipe".
    int x2 = 0;
    int y2 = 0;
    /// Gesture duration for "swipe" (0 = the engine's default 600 ms). Upstream
    /// `mouse_drag_down()` drags for 0.4 s, which is what makes the theme-pack
    /// card actually latch onto the floor slot instead of scrolling the list.
    int swipe_duration_ms = 0;
    int key_code = 0;
    bool matched = false;
    bool tapped = false;
    std::string error;
    int batch_index = 0;
    int batch_size = 0;
    int64_t cooldown_remaining_ms = 0;
    /// Settle time the gate was blocked for (internal, also reported).
    int wait_ms = 0;

    [[nodiscard]] std::string toJson() const;
};

/// One-shot JSON for a decision (same shape the JNI bridge logs).
[[nodiscard]] std::string taskStepJson(const TaskStep& step);

/**
 * Deterministic anchor source.
 *
 * The pipelines are a long state machine, and the host CTest suite has no
 * OpenCV: this seam lets the tests (and a future frame replay) drive every
 * pipeline with scripted screens instead of real pixels. When no source is
 * installed the runner uses `AnchorEngine` exactly as it does on the phone.
 */
class TaskAnchorSource {
public:
    virtual ~TaskAnchorSource() = default;
    /// One anchor per id; a non-empty `error` means "not on this screen".
    [[nodiscard]] virtual AnchorMatch match(const std::string& id) const = 0;
    /// Every instance of a multi-target id (may be empty).
    [[nodiscard]] virtual std::vector<AnchorMatch> matchAll(const std::string& id) const = 0;
    /// Optional window-aware variant. The default forwards to `match()`;
    /// `AnchorSourceAdapter` overrides it with a real `AnchorEngine` query so a
    /// test can assert the search window a pipeline actually used (the
    /// `base/clear_all_caches_assets` "must stay Clam" guard).
    [[nodiscard]] virtual AnchorMatch matchInWindow(const std::string& id,
                                                    SearchWindow window) const {
        (void)window;
        return match(id);
    }
};

/**
 * The task engine. One instance per daemon native handle; `step()` is called
 * once per captured frame (the caller owns the cadence) and always answers with
 * exactly one decision, so the engine can never spin on a stale screen.
 */
class TaskRunner {
public:
    TaskRunner(AnchorEngine& anchors, IDeviceBridge& bridge,
               IEventSink* sink = nullptr);
    ~TaskRunner();

    TaskRunner(const TaskRunner&) = delete;
    TaskRunner& operator=(const TaskRunner&) = delete;

    /// Starts `task_id` (a single id or `batch:a,b,c`). Unknown ids fail here.
    bool start(const std::string& task_id, const TaskConfig& config);
    /// Convenience: parse `config_json` (`{"ok":false}` semantics via `error`).
    bool startWithJson(const std::string& task_id, std::string_view config_json,
                       std::string* error = nullptr);

    void stop();
    [[nodiscard]] bool running() const;
    [[nodiscard]] std::string activeTask() const;
    [[nodiscard]] int batchIndex() const;
    [[nodiscard]] int batchSize() const;
    [[nodiscard]] std::vector<std::string> batchQueue() const;
    [[nodiscard]] const TaskConfig& config() const;

    /// One decision for one frame.
    TaskStep step(const FrameView& frame);

    /// Optional `best.onnx` node detector for the Mirror Dungeon map page.
    void setOcrEngine(OcrEngine* ocr);
    /// Swaps the pixel matcher for a deterministic source (nullptr = real pixels).
    void setAnchorSource(const TaskAnchorSource* source);
    /// Clock seam (host tests inject a fake monotonic clock).
    void setClock(std::function<int64_t()> now_ms);
    /// Overrides the post-tap cooldown (also settable through TaskConfig).
    void setCooldownMs(int cooldown_ms);

    [[nodiscard]] std::string statusJson() const;

    /// Diagnostics: the theme pack preferences the mirror pipeline loaded from
    /// `<resourceDir>/assets/theme_pack_list.json` (plus the app's own weights).
    [[nodiscard]] std::string themePackPrefsJson() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace aalc
