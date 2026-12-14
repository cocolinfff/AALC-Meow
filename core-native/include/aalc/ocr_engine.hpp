// AALC-Android — RapidOCR PP-OCRv4 + AALC Mirror-Dungeon node detector.
//
// Two ONNX Runtime Mobile graphs, both loaded lazily from
// `<resourceDir>/models/` on the first call and then kept alive (loading a
// PP-OCRv4 pair costs ~1 s, which is far too slow to repeat per frame):
//
//   ch_PP-OCRv4_det_infer.onnx   DBNet text detector
//   ch_PP-OCRv4_rec_infer.onnx   CRNN recognizer (CTC), no angle classifier
//   ppocr_keys_v1.txt            UTF-8 newline-delimited character dictionary
//   best.onnx                    AALC's 9.4 MB map node detector
//                                (input 1x3x544x960, letterbox pad 114, 7 classes)
//
// Session options are deliberately RFC-001-conservative: 2 intra-op threads,
// ORT_ENABLE_ALL graph optimisation, CPU memory arena + memory pattern on.
// That is enough for an 1280x720 lobby screen and keeps the LMK away from the
// privileged daemon process.
//
// Everything here is compiled out unless the build defines AALC_WITH_ONNXRUNTIME
// *and* AALC_WITH_OPENCV (image resize/contours/CLAHE come from OpenCV). The
// fallback path still returns well-formed JSON so the app UI can show a real
// "not built in" message instead of an empty binder reply.

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "aalc/device_bridge.hpp"

namespace aalc {

/// One map-node detection produced by `best.onnx` (upstream `search_road.py`).
///
/// Coordinates are device pixels in *frame* space: the 960x544 letterbox is
/// undone using the same scale/pad the preprocessing used, so `cx, cy` can be
/// tapped directly.
struct DetectedNode {
    std::string class_name;   ///< upstream class label, e.g. "boss_battle"
    int class_id = -1;
    float score = 0.0f;
    int x = 0;                ///< box top-left (un-letterboxed), device px
    int y = 0;
    int w = 0;
    int h = 0;
    int cx = 0;               ///< box centre, device px
    int cy = 0;
};

class OcrEngine {
public:
    explicit OcrEngine(std::string resource_dir = std::string());
    ~OcrEngine();

    OcrEngine(const OcrEngine&) = delete;
    OcrEngine& operator=(const OcrEngine&) = delete;

    /// Default phone-side asset root (`/data/local/tmp/aalc`).
    [[nodiscard]] static std::string defaultResourceDir();

    /// True when this build links ONNX Runtime Mobile + OpenCV.
    [[nodiscard]] bool available() const;

    [[nodiscard]] const std::string& resourceDir() const;
    void setResourceDir(std::string resource_dir);

    /**
     * Runs RapidOCR on one ROI of the frame (base 1280x720 coordinates).
     * `roi_w <= 0 || roi_h <= 0` OCRs the whole frame.
     *
     * Returns JSON:
     *   { "ok": true, "det_ms": 41.2, "rec_ms": 96.4, "total_ms": 137.7,
     *     "box_count": 3,
     *     "lines": [ { "text": "ENKEPHALIN", "score": 0.97, "box": [x,y,w,h] } ] }
     */
    [[nodiscard]] std::string runOcr(const FrameView& frame, int roi_x, int roi_y,
                                     int roi_w, int roi_h);

    /**
     * One inference pass of AALC's Mirror Dungeon map node detector
     * (`best.onnx`, input 1x3x544x960, pad 114, 1/255).
     *
     * Returns JSON: { "ok": true, "infer_ms": 210.5, "detections": 7, ... }
     */
    [[nodiscard]] std::string benchmarkNodeDetector(const FrameView& frame);

    /**
     * Runs `best.onnx` and returns the NMS-filtered node boxes in frame pixels.
     *
     * Mirrors upstream `search_road.py::identify_nodes`: 960x544 letterbox with
     * pad 114, per-anchor argmax over the 7 classes
     * `{battle, boss_battle, event, focused_encounter, risky_encounter, shop,
     * abnormality_focused_encounter}`, confidence gate, then IoU NMS.
     *
     * Both YOLOv8 layouts are accepted (`[1, 4+C, N]` and `[1, N, 4+C]`).
     * Returns an empty vector when the build has no ONNX Runtime / OpenCV, when
     * `best.onnx` is missing, or when the frame is invalid.
     */
    [[nodiscard]] std::vector<DetectedNode> detectNodes(
        const FrameView& frame, float conf_threshold = 0.40f,
        float iou_threshold = 0.40f);

    /**
     * Drops the `best.onnx` session (and its ORT memory arena).
     *
     * The Mirror Dungeon map is the only consumer of the 9.4 MB node detector,
     * so the task runner releases it as soon as it leaves the map page. That
     * keeps the privileged daemon comfortably under the 250 MB RSS ceiling.
     *
     * @return true when a session was actually resident and has been freed.
     */
    bool releaseNodeDetector();

    /// When true, every `benchmarkNodeDetector` call releases the session as
    /// soon as it has answered (diagnostics from the app should not pin ~120 MB
    /// of ORT arena in the daemon forever).
    void setReleaseNodeDetectorAfterBenchmark(bool release);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    bool release_node_detector_after_benchmark_ = false;
};

/// Letterbox geometry for one frame -> `best.onnx`'s 960x544 input.
struct NodeLetterbox {
    float scale = 1.0f;
    int scaled_w = 0;
    int scaled_h = 0;
    int pad_x = 0;
    int pad_y = 0;
};

/// Upstream `search_road.py::identify_nodes` class order (must not be reordered:
/// the ONNX head emits channels in exactly this order).
inline constexpr const char* kNodeDetectionClassNames[] = {
    "battle",
    "boss_battle",
    "event",
    "focused_encounter",
    "risky_encounter",
    "shop",
    "abnormality_focused_encounter",
};
inline constexpr int kNodeDetectionClassCount = 7;

/**
 * Decodes a raw `best.onnx` output tensor into frame-pixel detections.
 *
 * Pure (no ORT / OpenCV), so the host CTest suite can validate the decode path
 * without the model: per-anchor argmax over the class channels, confidence
 * gate, inverse letterbox into frame pixels, IoU NMS, then a stable
 * top-to-bottom / left-to-right tap order.
 *
 * Both YOLOv8 layouts are accepted (`[1, 4+C, N]` and `[1, N, 4+C]`).
 *
 * A class count other than [kNodeDetectionClassCount] is rejected via `error`
 * (the model is not the one this decoder was written for) rather than silently
 * clamping the channel range to the wrong classes. Returns empty on rejection.
 */
[[nodiscard]] std::vector<DetectedNode> decodeNodeOutput(
    const float* data, const std::vector<int64_t>& output_shape,
    const NodeLetterbox& letterbox, int frame_width, int frame_height,
    float conf_threshold, float iou_threshold, int* classes_out = nullptr,
    float* max_score_out = nullptr, std::string* error = nullptr);

}  // namespace aalc
