// AALC-Android — host-only synthetic scene helpers for the smoke demo and the
// CTest suite. Not compiled into the Android library.
//
// A scene is a real 1280x720 RGBA8888 buffer with a 5120 byte stride, exactly
// what a MediaProjection frame looks like, so the demo exercises the same
// downsample / diff / match code path the device build uses.

#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "aalc/device_bridge.hpp"
#include "aalc/smoke_engine.hpp"
#include "aalc/vision.hpp"

namespace aalc::test {

inline constexpr int kSceneWidth = 1280;
inline constexpr int kSceneHeight = 720;
inline constexpr int kSceneStride = kSceneWidth * 4;
inline constexpr int kCell = kSceneWidth / kLumaCols;  // 8 px per luma cell

/// Builds a 1280x720 RGBA frame out of rectangles and anchor sprites.
class SceneBuilder {
public:
    SceneBuilder() : bytes_(static_cast<std::size_t>(kSceneStride) * kSceneHeight, 0) {
        clear(36);
    }

    void clear(uint8_t luma) {
        fill(Rect{0, 0, kSceneWidth, kSceneHeight}, luma, luma, luma);
    }

    void fill(const Rect& r, uint8_t red, uint8_t green, uint8_t blue) {
        const int x0 = std::max(0, r.x);
        const int y0 = std::max(0, r.y);
        const int x1 = std::min(kSceneWidth, r.x + r.width);
        const int y1 = std::min(kSceneHeight, r.y + r.height);
        for (int y = y0; y < y1; ++y) {
            uint8_t* row = bytes_.data() + static_cast<std::size_t>(y) * kSceneStride;
            for (int x = x0; x < x1; ++x) {
                uint8_t* px = row + static_cast<std::size_t>(x) * 4;
                px[0] = red;
                px[1] = green;
                px[2] = blue;
                px[3] = 255;
            }
        }
    }

    /// Paint a sprite at `grid_rect` (luma-grid cells), upscaled to 8x8 blocks.
    /// Colour channels are scaled by intensity, so the block luma equals the
    /// sprite's LumaTemplate value for the same paint.
    void drawSprite(const PatternSprite& sprite, PaintColor paint,
                    const GridRect& grid_rect) {
        for (int y = 0; y < sprite.height; ++y) {
            for (int x = 0; x < sprite.width; ++x) {
                const uint32_t k = sprite.at(x, y);
                const uint8_t r = static_cast<uint8_t>(paint.r * k / 255u);
                const uint8_t g = static_cast<uint8_t>(paint.g * k / 255u);
                const uint8_t b = static_cast<uint8_t>(paint.b * k / 255u);
                fill(Rect{(grid_rect.x + x) * kCell, (grid_rect.y + y) * kCell,
                          kCell, kCell},
                     r, g, b);
            }
        }
    }

    void drawAnchor(const AnchorSpec& anchor) {
        drawSprite(anchor.sprite, anchor.paint, anchor.expected);
    }

    /// Deterministic "live UI" animation far away from every search ROI.
    /// A different `serial` produces a different HUD brightness, which is what
    /// makes repeated pushes look like a redrawing screen to FrameDiffFilter.
    void drawHud(int serial) {
        const uint8_t v = static_cast<uint8_t>(40 + ((serial * 73) % 160));
        fill(Rect{10 * kCell, 81 * kCell, 140 * kCell, 9 * kCell}, v, v, v);
    }

    [[nodiscard]] FrameView view(int64_t timestamp_ms = 0) const {
        FrameView f;
        f.rgba_data = bytes_.data();
        f.width = kSceneWidth;
        f.height = kSceneHeight;
        f.stride = kSceneStride;
        f.timestamp_ms = timestamp_ms;
        return f;
    }

    [[nodiscard]] const std::vector<uint8_t>& bytes() const { return bytes_; }

private:
    std::vector<uint8_t> bytes_;
};

/// Records taps / swipes instead of injecting input.
struct MockDeviceBridge : IDeviceBridge {
    struct Tap {
        int x;
        int y;
        int duration_ms;
    };
    struct Swipe {
        int x1;
        int y1;
        int x2;
        int y2;
        int duration_ms;
    };

    std::vector<Tap> taps;
    std::vector<Swipe> swipes;
    std::vector<int> keys;
    int capture_calls = 0;
    bool reject_taps = false;
    /// When false the bridge refuses key injection (task runners must then fall
    /// back to their touch path, exactly like a device without InputManager).
    bool accept_keys = true;

    bool captureFrame(FrameView&) override {
        ++capture_calls;
        return false;  // push mode: frames come from the caller
    }

    bool tap(int x, int y, int duration_ms) override {
        taps.push_back(Tap{x, y, duration_ms});
        return !reject_taps;
    }

    bool swipe(int x1, int y1, int x2, int y2, int duration_ms) override {
        swipes.push_back(Swipe{x1, y1, x2, y2, duration_ms});
        return true;
    }

    bool keyEvent(int key_code) override {
        keys.push_back(key_code);
        return accept_keys && !reject_taps;
    }
};

/// Records every sink callback so tests can assert the transition sequence.
struct RecordingSink : IEventSink {
    struct StateEvent {
        CoreState state;
        std::string detail;
    };
    struct LogEvent {
        LogLevel level;
        std::string tag;
        std::string message;
    };
    struct ErrorEvent {
        ErrorCode code;
        std::string message;
        bool recoverable;
    };
    struct TaskEvent {
        std::string event;
        std::string detail;
    };

    std::vector<StateEvent> states;
    std::vector<LogEvent> logs;
    std::vector<ErrorEvent> errors;
    std::vector<TaskEvent> task_events;

    void onStateChanged(CoreState state, const std::string& detail) override {
        states.push_back(StateEvent{state, detail});
    }
    void onLog(LogLevel level, const std::string& tag,
               const std::string& message) override {
        logs.push_back(LogEvent{level, tag, message});
    }
    void onError(ErrorCode code, const std::string& message,
                 bool recoverable) override {
        errors.push_back(ErrorEvent{code, message, recoverable});
    }
    void onTaskProgress(const std::string& event,
                        const std::string& detail) override {
        task_events.push_back(TaskEvent{event, detail});
    }
};

}  // namespace aalc::test
