// AALC-Android — RapidOCR PP-OCRv4 (DBNet + CRNN) and AALC node detector
// (see ocr_engine.hpp).

#include "aalc/ocr_engine.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

#include "aalc/json_lite.hpp"

#if defined(AALC_WITH_ONNXRUNTIME) && defined(AALC_WITH_OPENCV)
#define AALC_OCR_READY 1
#else
#define AALC_OCR_READY 0
#endif

#if AALC_OCR_READY
#include <onnxruntime_cxx_api.h>

#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#endif

namespace aalc {
namespace {

constexpr bool kOcrReady = AALC_OCR_READY != 0;

[[maybe_unused]] double elapsedSince(
    const std::chrono::steady_clock::time_point& begin) {
    const auto end = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::milli>(end - begin).count();
}

#if AALC_OCR_READY
[[nodiscard]] std::string dirWithModels(const std::string& resource_dir) {
    std::string base = resource_dir;
    if (base.empty()) base = OcrEngine::defaultResourceDir();
    if (!base.empty() && base.back() == '/') base.pop_back();
    return base + "/models/";
}
#endif

#if AALC_OCR_READY

// PP-OCRv4 detector preprocessing constants (PaddleOCR defaults).
constexpr float kDetMean[3] = {0.485f, 0.456f, 0.406f};
constexpr float kDetStd[3] = {0.229f, 0.224f, 0.225f};
constexpr float kDetBinaryThreshold = 0.30f;   // probability map threshold
constexpr float kDetBoxScoreThreshold = 0.30f; // mean prob inside the box
constexpr float kDetUnclipRatio = 1.5f;
constexpr int kDetMaxSide = 960;               // mobile budget: longer side <= 960
constexpr int kDetMinBox = 8;                  // min detected text box side (px)
constexpr int kDetMaxBoxes = 24;

// PP-OCRv4 recognizer preprocessing constants.
constexpr int kRecHeight = 48;
constexpr int kRecMaxWidth = 320;

// Text ROI upscaling: Theme Pack cards / shop cost plates are small enough
// that 18 px glyphs collapse below PP-OCRv4's comfortable size. Crops at or
// below this side are upscaled 2x with INTER_CUBIC before det/rec.
constexpr int kSmallRoiSide = 420;
constexpr double kSmallRoiUpscale = 2.0;

// Upstream `module/ocr/ocr.py:61` contrast enhancement.
constexpr double kClaheClipLimit = 2.0;
constexpr int kClaheTileSize = 8;

struct TextBox {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
    float score = 0.0f;
};

/// One ORT session + its cached I/O names.
struct OrtSession {
    std::unique_ptr<Ort::Session> session;
    std::string input_name;
    std::string output_name;
};

[[nodiscard]] std::string jsonBox(const TextBox& box) {
    return "[" + std::to_string(box.x) + "," + std::to_string(box.y) + "," +
           std::to_string(box.w) + "," + std::to_string(box.h) + "]";
}

/// Reads a UTF-8 dictionary (one character per line, trailing spaces preserved).
std::vector<std::string> readDictionary(const std::string& path, std::string* error) {
    std::vector<std::string> keys;
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        if (error != nullptr) *error = "cannot open dictionary: " + path;
        return keys;
    }
    std::string line;
    while (std::getline(file, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        keys.push_back(line);
    }
    if (keys.empty() && error != nullptr) {
        *error = "empty dictionary: " + path;
    }
    return keys;
}

/// Clamps an ROI to the frame and reports whether it is usable.
bool resolveRoi(const FrameView& frame, int rx, int ry, int rw, int rh,
                int* out_x, int* out_y, int* out_w, int* out_h) {
    if (!frame.valid()) return false;
    if (rw <= 0 || rh <= 0) {
        *out_x = 0;
        *out_y = 0;
        *out_w = frame.width;
        *out_h = frame.height;
        return true;
    }
    const int x = std::max(0, rx);
    const int y = std::max(0, ry);
    const int right = std::min(frame.width, rx + rw);
    const int bottom = std::min(frame.height, ry + rh);
    *out_x = x;
    *out_y = y;
    *out_w = right - x;
    *out_h = bottom - y;
    return *out_w > 8 && *out_h > 8;
}

#endif  // AALC_OCR_READY

}  // namespace

// ---------------------------------------------------------------------------
// best.onnx decode (pure; shared by the ORT path and the host unit tests)
// ---------------------------------------------------------------------------

namespace {

// AALC Mirror Dungeon node detector geometry (upstream `best.onnx`).
constexpr int kNodeInputHeight = 544;
constexpr int kNodeInputWidth = 960;
constexpr int kNodeLetterboxPad = 114;
constexpr float kNodeScoreThreshold = 0.25f;

/// Same maths as upstream: uniform scale, round, centre, integer pad.
[[maybe_unused]] NodeLetterbox computeLetterbox(int frame_width, int frame_height) {
    NodeLetterbox lb;
    if (frame_width <= 0 || frame_height <= 0) return lb;
    lb.scale = std::min(static_cast<float>(kNodeInputWidth) /
                            static_cast<float>(frame_width),
                        static_cast<float>(kNodeInputHeight) /
                            static_cast<float>(frame_height));
    lb.scaled_w = std::min(
        kNodeInputWidth,
        std::max(1, static_cast<int>(std::round(frame_width * lb.scale))));
    lb.scaled_h = std::min(
        kNodeInputHeight,
        std::max(1, static_cast<int>(std::round(frame_height * lb.scale))));
    lb.pad_x = (kNodeInputWidth - lb.scaled_w) / 2;
    lb.pad_y = (kNodeInputHeight - lb.scaled_h) / 2;
    return lb;
}

[[maybe_unused]] float boxIou(const DetectedNode& a, const DetectedNode& b) {
    const int64_t ax2 = static_cast<int64_t>(a.x) + a.w;
    const int64_t ay2 = static_cast<int64_t>(a.y) + a.h;
    const int64_t bx2 = static_cast<int64_t>(b.x) + b.w;
    const int64_t by2 = static_cast<int64_t>(b.y) + b.h;
    const int64_t ix = std::max<int64_t>(0, std::min(ax2, bx2) -
                                               std::max<int64_t>(a.x, b.x));
    const int64_t iy = std::max<int64_t>(0, std::min(ay2, by2) -
                                               std::max<int64_t>(a.y, b.y));
    if (ix == 0 || iy == 0) return 0.0f;
    const double inter = static_cast<double>(ix) * static_cast<double>(iy);
    const double uni = static_cast<double>(a.w) * a.h +
                       static_cast<double>(b.w) * b.h - inter;
    if (uni <= 0.0) return 0.0f;
    return static_cast<float>(inter / uni);
}

/// Class-agnostic greedy NMS, highest score first (OpenCV NMSBoxes semantics:
/// a box is dropped when IoU with an already-kept box exceeds `iou_threshold`).
[[maybe_unused]] std::vector<DetectedNode> nonMaximumSuppression(
    std::vector<DetectedNode> boxes, float iou_threshold) {
    std::stable_sort(boxes.begin(), boxes.end(),
                     [](const DetectedNode& a, const DetectedNode& b) {
                         return a.score > b.score;
                     });
    std::vector<DetectedNode> kept;
    kept.reserve(boxes.size());
    for (const DetectedNode& candidate : boxes) {
        bool suppressed = false;
        for (const DetectedNode& survivor : kept) {
            if (boxIou(candidate, survivor) > iou_threshold) {
                suppressed = true;
                break;
            }
        }
        if (!suppressed) kept.push_back(candidate);
    }
    return kept;
}

}  // namespace

std::vector<DetectedNode> decodeNodeOutput(
    const float* data, const std::vector<int64_t>& output_shape,
    const NodeLetterbox& lb, int frame_width, int frame_height,
    float conf_threshold, float iou_threshold, int* classes_out,
    float* max_score_out, std::string* error) {
    std::vector<DetectedNode> detections;
    if (max_score_out != nullptr) *max_score_out = 0.0f;
    if (classes_out != nullptr) *classes_out = 0;
    if (data == nullptr || output_shape.size() != 3 || output_shape[1] <= 0 ||
        output_shape[2] <= 0) {
        if (error != nullptr) *error = "unexpected node detector output rank";
        return detections;
    }

    const int64_t dim1 = output_shape[1];
    const int64_t dim2 = output_shape[2];
    // YOLOv8 exports [1, 4+C, N]; some tools transpose it to [1, N, 4+C].
    // The channel axis is the small one (4+C = 11 here).
    const bool channels_first = dim1 <= dim2;
    const int64_t channels = channels_first ? dim1 : dim2;
    const int64_t anchors = channels_first ? dim2 : dim1;
    const auto at = [&](int64_t anchor, int64_t channel) -> float {
        return channels_first ? data[channel * anchors + anchor]
                              : data[anchor * channels + channel];
    };

    const int class_count = static_cast<int>(channels) - 4;
    if (classes_out != nullptr) *classes_out = std::max(0, class_count);
    if (class_count <= 0) {
        if (error != nullptr) *error = "node detector output has no classes";
        return detections;
    }
    if (class_count != kNodeDetectionClassCount) {
        // Never clamp to the wrong channels: a different head means a different
        // model, and every downstream road weight would be nonsense.
        if (error != nullptr) {
            *error = "unexpected node detector class count " +
                     std::to_string(class_count) + " (expected " +
                     std::to_string(kNodeDetectionClassCount) + ")";
        }
        return detections;
    }

    const float inv_scale = lb.scale > 0.0f ? 1.0f / lb.scale : 1.0f;
    const auto frameX = [&](float v) {
        const int px = static_cast<int>(
            std::lround((v - static_cast<float>(lb.pad_x)) * inv_scale));
        return std::clamp(px, 0, std::max(0, frame_width - 1));
    };
    const auto frameY = [&](float v) {
        const int py = static_cast<int>(
            std::lround((v - static_cast<float>(lb.pad_y)) * inv_scale));
        return std::clamp(py, 0, std::max(0, frame_height - 1));
    };

    std::vector<DetectedNode> candidates;
    for (int64_t a = 0; a < anchors; ++a) {
        // Per-anchor argmax over the class channels (already sigmoid-activated
        // by the ONNX export, unlike raw YOLO logits).
        int best_class = 0;
        float best_score = at(a, 4);
        for (int c = 1; c < class_count; ++c) {
            const float v = at(a, 4 + c);
            if (v > best_score) {
                best_score = v;
                best_class = c;
            }
        }
        if (max_score_out != nullptr && best_score > *max_score_out) {
            *max_score_out = best_score;
        }
        if (best_score < conf_threshold) continue;

        const float lx = at(a, 0);
        const float ly = at(a, 1);
        const float lw = at(a, 2);
        const float lh = at(a, 3);

        DetectedNode det;
        det.class_id = best_class;
        det.class_name = kNodeDetectionClassNames[best_class];
        det.score = best_score;
        const int left = frameX(lx - lw * 0.5f);
        const int top = frameY(ly - lh * 0.5f);
        const int right = frameX(lx + lw * 0.5f);
        const int bottom = frameY(ly + lh * 0.5f);
        det.x = left;
        det.y = top;
        det.w = std::max(1, right - left);
        det.h = std::max(1, bottom - top);
        det.cx = frameX(lx);
        det.cy = frameY(ly);
        candidates.push_back(std::move(det));
    }

    detections = nonMaximumSuppression(std::move(candidates), iou_threshold);

    // Stable, tap-order-friendly output: top-to-bottom, then left-to-right.
    std::stable_sort(detections.begin(), detections.end(),
                     [](const DetectedNode& a, const DetectedNode& b) {
                         if (a.cy != b.cy) return a.cy < b.cy;
                         return a.cx < b.cx;
                     });
    return detections;
}

// ---------------------------------------------------------------------------
// Impl
// ---------------------------------------------------------------------------

struct OcrEngine::Impl {
    std::string resource_dir;
    std::mutex mutex;

#if AALC_OCR_READY
    Ort::Env env{ORT_LOGGING_LEVEL_WARNING, "aalc-ocr"};
    Ort::SessionOptions session_options;

    OrtSession det;
    OrtSession rec;
    OrtSession node;

    std::vector<std::string> keys;
    bool keys_loaded = false;

    void configureSessionOptions() {
        // RFC-001 §6.2: bounded CPU budget + memory arena/pattern on so ORT
        // reuses buffers instead of asking the kernel for new pages per frame.
        session_options.SetIntraOpNumThreads(2);
        session_options.SetInterOpNumThreads(1);
        session_options.SetGraphOptimizationLevel(
            GraphOptimizationLevel::ORT_ENABLE_ALL);
        session_options.EnableCpuMemArena();
        session_options.EnableMemPattern();
    }

    bool ensureSession(OrtSession& target, const std::string& path,
                       std::string* error) {
        if (target.session) return true;
        if (!std::ifstream(path, std::ios::binary)) {
            if (error != nullptr) *error = "model not found: " + path;
            return false;
        }
        try {
            target.session = std::make_unique<Ort::Session>(
                env, path.c_str(), session_options);
        } catch (const std::exception& e) {
            if (error != nullptr) *error = "cannot load " + path + ": " + e.what();
            target.session.reset();
            return false;
        } catch (...) {
            if (error != nullptr) *error = "cannot load " + path;
            target.session.reset();
            return false;
        }
        Ort::AllocatorWithDefaultOptions allocator;
        auto input = target.session->GetInputNameAllocated(0, allocator);
        auto output = target.session->GetOutputNameAllocated(0, allocator);
        target.input_name = std::string(input.get());
        target.output_name = std::string(output.get());
        return true;
    }

    bool ensureDetRec(std::string* error) {
        const std::string dir = dirWithModels(resource_dir);
        if (!ensureSession(det, dir + "ch_PP-OCRv4_det_infer.onnx", error)) {
            return false;
        }
        if (!ensureSession(rec, dir + "ch_PP-OCRv4_rec_infer.onnx", error)) {
            return false;
        }
        if (!keys_loaded) {
            keys = readDictionary(dir + "ppocr_keys_v1.txt", error);
            if (keys.empty()) return false;
            keys_loaded = true;
        }
        return true;
    }

    /// Runs one session with a single float input and returns the first output
    /// (data pointer + shape). The Value stays alive in `holder`.
    bool runOnce(OrtSession& target, std::vector<float>& input,
                 std::vector<int64_t>& shape, Ort::Value& holder,
                 std::vector<int64_t>* out_shape, std::string* error) {
        try {
            const Ort::MemoryInfo memory =
                Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
            Ort::Value tensor = Ort::Value::CreateTensor<float>(
                memory, input.data(), input.size(), shape.data(), shape.size());
            const char* in_names[] = {target.input_name.c_str()};
            const char* out_names[] = {target.output_name.c_str()};
            std::vector<Ort::Value> outputs = target.session->Run(
                Ort::RunOptions{nullptr}, in_names, &tensor, 1, out_names, 1);
            if (outputs.empty()) {
                if (error != nullptr) *error = "session returned no outputs";
                return false;
            }
            holder = std::move(outputs[0]);
            const auto info = holder.GetTensorTypeAndShapeInfo();
            *out_shape = info.GetShape();
            return true;
        } catch (const std::exception& e) {
            if (error != nullptr) *error = std::string("inference failed: ") + e.what();
            return false;
        } catch (...) {
            if (error != nullptr) *error = "inference failed";
            return false;
        }
    }

    /// Frame -> RGB (base coordinates, no resize: ROI handling is per stage).
    bool frameToRgb(const FrameView& frame, cv::Mat& out) {
        if (!frame.valid()) return false;
        cv::Mat rgba(frame.height, frame.width, CV_8UC4,
                     const_cast<uint8_t*>(frame.rgba_data), frame.stride);
        cv::cvtColor(rgba, out, cv::COLOR_RGBA2RGB);
        return true;
    }

    // ---------------- detector ----------------

    std::vector<TextBox> detectText(const cv::Mat& rgb_roi, float* det_ms,
                                    std::string* error) {
        std::vector<TextBox> boxes;
        const auto begin = std::chrono::steady_clock::now();

        const int src_w = rgb_roi.cols;
        const int src_h = rgb_roi.rows;
        if (src_w <= 0 || src_h <= 0) {
            if (error != nullptr) *error = "empty ROI";
            return boxes;
        }

        // Keep the aspect ratio, cap the long side at 960px and round both sides
        // up to a multiple of 32 (DBNet requires /32 feature maps).
        float scale = 1.0f;
        const int longest = std::max(src_w, src_h);
        if (longest > kDetMaxSide) {
            scale = static_cast<float>(kDetMaxSide) / static_cast<float>(longest);
        }
        // DBNet needs both sides padded up to a multiple of 32.
        const auto round32 = [](int v) { return std::max(32, ((v + 31) / 32) * 32); };
        const int in_w = round32(static_cast<int>(std::round(src_w * scale)));
        const int in_h = round32(static_cast<int>(std::round(src_h * scale)));

        cv::Mat resized;
        cv::resize(rgb_roi, resized, cv::Size(in_w, in_h), 0, 0, cv::INTER_LINEAR);

        std::vector<float> input(static_cast<std::size_t>(3) * in_w * in_h, 0.0f);
        const std::size_t plane = static_cast<std::size_t>(in_w) * in_h;
        for (int y = 0; y < in_h; ++y) {
            const cv::Vec3b* row = resized.ptr<cv::Vec3b>(y);
            for (int x = 0; x < in_w; ++x) {
                const cv::Vec3b px = row[x];
                const std::size_t idx = static_cast<std::size_t>(y) * in_w + x;
                for (int c = 0; c < 3; ++c) {
                    const float v = static_cast<float>(px[c]) / 255.0f;
                    input[c * plane + idx] = (v - kDetMean[c]) / kDetStd[c];
                }
            }
        }

        std::vector<int64_t> shape = {1, 3, in_h, in_w};
        Ort::Value output_holder{nullptr};
        std::vector<int64_t> out_shape;
        if (!runOnce(det, input, shape, output_holder, &out_shape, error)) {
            return boxes;
        }
        if (out_shape.size() < 3) {
            if (error != nullptr) *error = "unexpected detector output rank";
            return boxes;
        }
        const int out_h = static_cast<int>(out_shape[out_shape.size() - 2]);
        const int out_w = static_cast<int>(out_shape[out_shape.size() - 1]);
        if (out_h <= 0 || out_w <= 0) {
            if (error != nullptr) *error = "empty detector output dimensions";
            return boxes;
        }
        const float* prob = output_holder.GetTensorData<float>();

        cv::Mat prob_mat(out_h, out_w, CV_32F, const_cast<float*>(prob));
        cv::Mat binary;
        cv::threshold(prob_mat, binary, kDetBinaryThreshold, 255.0, cv::THRESH_BINARY);
        binary.convertTo(binary, CV_8U);

        std::vector<std::vector<cv::Point>> contours;
        cv::findContours(binary, contours, cv::RETR_LIST, cv::CHAIN_APPROX_SIMPLE);

        // Map detector output coordinates directly back to source ROI pixels
        // so the `round32` resize stretch is inverted accurately on both axes.
        const float map_x = static_cast<float>(src_w) / static_cast<float>(out_w);
        const float map_y = static_cast<float>(src_h) / static_cast<float>(out_h);

        for (const std::vector<cv::Point>& contour : contours) {
            const cv::Rect bbox = cv::boundingRect(contour);
            if (bbox.width < 3 || bbox.height < 3) continue;

            cv::Mat mask = cv::Mat::zeros(prob_mat.size(), CV_8U);
            cv::drawContours(mask, std::vector<std::vector<cv::Point>>{contour}, 0, 255,
                             cv::FILLED);
            const float score = static_cast<float>(cv::mean(prob_mat, mask)[0]);
            if (score < kDetBoxScoreThreshold) continue;

            // Back to ROI pixels, then unclip by the RapidOCR 1.5 ratio.
            float x = static_cast<float>(bbox.x) * map_x;
            float y = static_cast<float>(bbox.y) * map_y;
            float w = static_cast<float>(bbox.width) * map_x;
            float h = static_cast<float>(bbox.height) * map_y;
            const float pad_x = w * (kDetUnclipRatio - 1.0f) * 0.5f;
            const float pad_y = h * (kDetUnclipRatio - 1.0f) * 0.5f;
            x -= pad_x;
            y -= pad_y;
            w += 2.0f * pad_x;
            h += 2.0f * pad_y;

            const int ix = std::max(0, static_cast<int>(std::floor(x)));
            const int iy = std::max(0, static_cast<int>(std::floor(y)));
            const int right = std::min(src_w, static_cast<int>(std::ceil(x + w)));
            const int bottom = std::min(src_h, static_cast<int>(std::ceil(y + h)));
            const int iw = right - ix;
            const int ih = bottom - iy;
            if (iw < kDetMinBox || ih < kDetMinBox) continue;

            TextBox box;
            box.x = ix;
            box.y = iy;
            box.w = iw;
            box.h = ih;
            box.score = score;
            boxes.push_back(box);
        }

        // Reading order: top-to-bottom, then left-to-right. A 10px row bucket
        // keeps two boxes on the same visual line ordered by x.
        std::stable_sort(boxes.begin(), boxes.end(), [](const TextBox& a, const TextBox& b) {
            if (std::abs(a.y - b.y) > 10) return a.y < b.y;
            return a.x < b.x;
        });
        if (static_cast<int>(boxes.size()) > kDetMaxBoxes) {
            boxes.resize(static_cast<std::size_t>(kDetMaxBoxes));
        }
        if (det_ms != nullptr) *det_ms = static_cast<float>(elapsedSince(begin));
        return boxes;
    }

    // ---------------- recogniser ----------------

    std::string recognizeOne(const cv::Mat& rgb_roi, const TextBox& box,
                             int class_count, float* score_out) {
        if (box.w <= 0 || box.h <= 0) return {};
        if (box.x >= rgb_roi.cols || box.y >= rgb_roi.rows) return {};

        const cv::Rect rect(box.x, box.y,
                            std::min(box.w, rgb_roi.cols - box.x),
                            std::min(box.h, rgb_roi.rows - box.y));
        if (rect.width <= 0 || rect.height <= 0) return {};

        cv::Mat crop = rgb_roi(rect);
        const float ratio = static_cast<float>(rect.width) / static_cast<float>(rect.height);
        int rec_w = static_cast<int>(std::round(kRecHeight * ratio));
        rec_w = std::min(kRecMaxWidth, std::max(8, rec_w));

        cv::Mat resized;
        cv::resize(crop, resized, cv::Size(rec_w, kRecHeight), 0, 0, cv::INTER_LINEAR);

        // Right-pad to a fixed width so the CHW buffer is contiguous/shape-stable.
        const int padded_w = kRecMaxWidth;
        std::vector<float> input(
            static_cast<std::size_t>(3) * kRecHeight * padded_w, 0.0f);
        const std::size_t plane = static_cast<std::size_t>(kRecHeight) * padded_w;
        for (int y = 0; y < kRecHeight; ++y) {
            const cv::Vec3b* row = resized.ptr<cv::Vec3b>(y);
            for (int x = 0; x < padded_w; ++x) {
                const std::size_t idx = static_cast<std::size_t>(y) * padded_w + x;
                for (int c = 0; c < 3; ++c) {
                    const float v = x < rec_w ? static_cast<float>(row[x][c]) / 255.0f : 0.0f;
                    input[c * plane + idx] = (v - 0.5f) / 0.5f;
                }
            }
        }

        std::vector<int64_t> shape = {1, 3, kRecHeight, padded_w};
        Ort::Value holder{nullptr};
        std::vector<int64_t> out_shape;
        std::string error;
        if (!runOnce(rec, input, shape, holder, &out_shape, &error)) {
            return {};
        }
        if (out_shape.size() < 2) return {};

        const float* logits = holder.GetTensorData<float>();
        int64_t steps = 0;
        int64_t classes = 0;
        bool time_major = true;
        if (out_shape.size() == 3) {
            // [1, T, C] is the PaddleOCR export; tolerate [1, C, T] as well.
            if (out_shape[2] == class_count) {
                steps = out_shape[1];
                classes = out_shape[2];
                time_major = true;
            } else if (out_shape[1] == class_count) {
                steps = out_shape[2];
                classes = out_shape[1];
                time_major = false;
            } else {
                steps = out_shape[1];
                classes = out_shape[2];
                time_major = true;
            }
        } else {
            steps = out_shape[0];
            classes = out_shape[1];
            time_major = true;
        }
        if (steps <= 0 || classes <= 0) return {};

        std::string text;
        double score_sum = 0.0;
        int score_count = 0;
        int64_t previous = -1;
        for (int64_t t = 0; t < steps; ++t) {
            int64_t best = 0;
            float best_value = logits[time_major ? t * classes + 0 : 0 * steps + t];
            for (int64_t c = 1; c < classes; ++c) {
                const float value =
                    logits[time_major ? t * classes + c : c * steps + t];
                if (value > best_value) {
                    best_value = value;
                    best = c;
                }
            }
            if (best == 0 || best == previous) {
                previous = best;
                continue;
            }
            previous = best;
            const std::size_t dict_index = static_cast<std::size_t>(best - 1);
            if (dict_index < keys.size()) text += keys[dict_index];
            // Softmax is monotonic, so the raw max doubles as a confidence proxy.
            score_sum += best_value;
            ++score_count;
        }
        if (score_out != nullptr) {
            *score_out = score_count > 0
                             ? static_cast<float>(score_sum / score_count)
                             : 0.0f;
        }
        return text;
    }

    std::string runOcrUnlocked(const FrameView& frame, int rx, int ry, int rw, int rh);

    /// Shared `best.onnx` pipeline: letterbox -> session -> class argmax ->
    /// confidence gate -> IoU NMS -> un-letterbox. Tolerates both YOLOv8
    /// output layouts. `out_shape`/`max_score` are diagnostics for the
    /// benchmark JSON; `classes` reports the channel-derived class count.
    std::vector<DetectedNode> runNodeDetectorUnlocked(
        const FrameView& frame, float conf_threshold, float iou_threshold,
        std::string* error, std::vector<int64_t>* out_shape, float* max_score,
        int* classes);

    std::string benchmarkNodeUnlocked(const FrameView& frame);
#endif  // AALC_OCR_READY
};

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

#if AALC_OCR_READY

std::string OcrEngine::Impl::runOcrUnlocked(const FrameView& frame, int rx, int ry,
                                            int rw, int rh) {
    const auto begin = std::chrono::steady_clock::now();

    std::string json;
    json += "{";
    json += jsonlite::member("engine", jsonlite::quote("rapidocr_ppocrv4")) + ",";
    json += jsonlite::member("available", jsonlite::boolean(true)) + ",";

    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
    if (!resolveRoi(frame, rx, ry, rw, rh, &x, &y, &w, &h)) {
        json += jsonlite::member("ok", "false") + ",";
        json += jsonlite::member("det_ms", "0") + ",";
        json += jsonlite::member("rec_ms", "0") + ",";
        json += jsonlite::member("total_ms", "0") + ",";
        json += jsonlite::member("box_count", "0") + ",";
        json += jsonlite::member("lines", "[]") + ",";
        json += jsonlite::member("error", jsonlite::quote("invalid frame or ROI"));
        json += "}";
        return json;
    }

    std::string error;
    if (!ensureDetRec(&error)) {
        json += jsonlite::member("ok", "false") + ",";
        json += jsonlite::member("roi", "[" + std::to_string(x) + "," + std::to_string(y) +
                                            "," + std::to_string(w) + "," +
                                            std::to_string(h) + "]") + ",";
        json += jsonlite::member("det_ms", "0") + ",";
        json += jsonlite::member("rec_ms", "0") + ",";
        json += jsonlite::member("total_ms", jsonlite::number(elapsedSince(begin), 3)) + ",";
        json += jsonlite::member("box_count", "0") + ",";
        json += jsonlite::member("lines", "[]") + ",";
        json += jsonlite::member("error", jsonlite::quote(error));
        json += "}";
        return json;
    }

    cv::Mat rgb;
    if (!frameToRgb(frame, rgb)) {
        json += jsonlite::member("ok", "false") + ",";
        json += jsonlite::member("error", jsonlite::quote("invalid frame")) + ",";
        json += jsonlite::member("lines", "[]") + ",";
        json += jsonlite::member("box_count", "0") + ",";
        json += jsonlite::member("total_ms", jsonlite::number(elapsedSince(begin), 3));
        json += "}";
        return json;
    }
    const cv::Mat roi_rgb = rgb(cv::Rect(x, y, w, h));

    // Upstream `module/ocr/ocr.py:60-63` runs every OCR frame through
    // CLAHE(clipLimit=2.0, tileGridSize=(8,8)) on the luma plane and hands
    // RapidOCR the single-channel result (which it replicates to 3 channels).
    // Without it, 18 px text over dark Theme Pack card art comes back
    // empty/garbled from PP-OCRv4.
    cv::Mat luma;
    cv::cvtColor(roi_rgb, luma, cv::COLOR_RGB2GRAY);
    cv::Mat enhanced;
    cv::createCLAHE(kClaheClipLimit, cv::Size(kClaheTileSize, kClaheTileSize))
        ->apply(luma, enhanced);
    cv::Mat processed;
    cv::cvtColor(enhanced, processed, cv::COLOR_GRAY2RGB);

    // Small crops (Theme Pack cards, shop cost/floor plates) are below the
    // detector's comfortable text size: upscale 2x. `roi_scale` maps detected
    // boxes back to original frame pixels.
    float roi_scale = 1.0f;
    if (w <= kSmallRoiSide && h <= kSmallRoiSide) {
        cv::Mat upscaled;
        cv::resize(processed, upscaled, cv::Size(), kSmallRoiUpscale,
                   kSmallRoiUpscale, cv::INTER_CUBIC);
        processed = upscaled;
        roi_scale = static_cast<float>(kSmallRoiUpscale);
    }

    float det_ms = 0.0f;
    const std::vector<TextBox> boxes = detectText(processed, &det_ms, &error);

    const auto rec_begin = std::chrono::steady_clock::now();
    int class_count = static_cast<int>(keys.size()) + 1;  // blank + dictionary
    try {
        if (rec.session) {
            const auto info =
                rec.session->GetOutputTypeInfo(0).GetTensorTypeAndShapeInfo();
            const std::vector<int64_t> shape = info.GetShape();
            for (int64_t dim : shape) {
                if (dim > 1 && static_cast<std::size_t>(dim) >= keys.size() &&
                    static_cast<std::size_t>(dim) <= keys.size() + 3) {
                    class_count = static_cast<int>(dim);
                    break;
                }
            }
        }
    } catch (...) {
        // Keep the dictionary-derived class count.
    }
    // PaddleOCR's default dictionary is short one glyph (the space) relative to
    // the model's class count; append it when the shapes say so.
    if (static_cast<std::size_t>(class_count) == keys.size() + 2) {
        keys.emplace_back(" ");
    }
    if (static_cast<std::size_t>(class_count) < keys.size() + 1) {
        class_count = static_cast<int>(keys.size()) + 1;
    }

    // Boxes are in `processed` (possibly 2x) space; report them in frame space.
    const auto toOriginal = [roi_scale](int value) {
        return static_cast<int>(
            std::lround(static_cast<double>(value) / roi_scale));
    };

    std::string lines = "[";
    std::size_t emitted = 0;
    for (const TextBox& box : boxes) {
        float score = 0.0f;
        const std::string text = recognizeOne(processed, box, class_count, &score);
        if (text.empty()) continue;
        if (emitted != 0) lines += ",";
        ++emitted;
        const TextBox frame_box{
            toOriginal(box.x) + x, toOriginal(box.y) + y,
            std::max(1, toOriginal(box.w)), std::max(1, toOriginal(box.h))};
        lines += "{" + jsonlite::member("text", jsonlite::quote(text)) + "," +
                 jsonlite::member("score", jsonlite::number(score, 4)) + "," +
                 jsonlite::member("box", jsonBox(frame_box)) + "}";
    }
    lines += "]";
    const float rec_ms = static_cast<float>(elapsedSince(rec_begin));

    json += jsonlite::member("ok", jsonlite::boolean(boxes.empty() || emitted > 0)) + ",";
    json += jsonlite::member("roi", "[" + std::to_string(x) + "," + std::to_string(y) + "," +
                                         std::to_string(w) + "," + std::to_string(h) + "]") +
            ",";
    json += jsonlite::member("det_ms", jsonlite::number(det_ms, 3)) + ",";
    json += jsonlite::member("rec_ms", jsonlite::number(rec_ms, 3)) + ",";
    json += jsonlite::member("total_ms", jsonlite::number(elapsedSince(begin), 3)) + ",";
    json += jsonlite::member("box_count", std::to_string(boxes.size())) + ",";
    json += jsonlite::member("line_count", std::to_string(emitted)) + ",";
    json += jsonlite::member("lines", lines) + ",";
    json += jsonlite::member("error", jsonlite::quote(error));
    json += "}";
    return json;
}

std::vector<DetectedNode> OcrEngine::Impl::runNodeDetectorUnlocked(
    const FrameView& frame, float conf_threshold, float iou_threshold,
    std::string* error, std::vector<int64_t>* out_shape, float* max_score,
    int* classes) {
    std::vector<DetectedNode> detections;
    if (out_shape != nullptr) out_shape->clear();
    if (max_score != nullptr) *max_score = 0.0f;
    if (classes != nullptr) *classes = 0;

    if (!ensureSession(node, dirWithModels(resource_dir) + "best.onnx", error)) {
        return detections;
    }
    if (!frame.valid()) {
        if (error != nullptr) *error = "invalid frame";
        return detections;
    }

    cv::Mat rgb;
    if (!frameToRgb(frame, rgb)) {
        if (error != nullptr) *error = "frame conversion failed";
        return detections;
    }

    // Letterbox: keep the aspect ratio, centre the image, pad with 114 grey.
    const NodeLetterbox lb = computeLetterbox(rgb.cols, rgb.rows);
    cv::Mat letterboxed(kNodeInputHeight, kNodeInputWidth, CV_8UC3,
                        cv::Scalar(kNodeLetterboxPad, kNodeLetterboxPad,
                                   kNodeLetterboxPad));
    cv::Mat resized;
    cv::resize(rgb, resized, cv::Size(lb.scaled_w, lb.scaled_h), 0, 0,
               cv::INTER_LINEAR);
    resized.copyTo(letterboxed(cv::Rect(lb.pad_x, lb.pad_y, lb.scaled_w,
                                        lb.scaled_h)));

    // HWC uint8 -> CHW float 1/255 (upstream blobFromImage, swapRB=False).
    std::vector<float> input(static_cast<std::size_t>(3) * kNodeInputHeight *
                             kNodeInputWidth, 0.0f);
    const std::size_t plane =
        static_cast<std::size_t>(kNodeInputWidth) * kNodeInputHeight;
    for (int y = 0; y < kNodeInputHeight; ++y) {
        const cv::Vec3b* row = letterboxed.ptr<cv::Vec3b>(y);
        for (int x = 0; x < kNodeInputWidth; ++x) {
            const std::size_t idx =
                static_cast<std::size_t>(y) * kNodeInputWidth + x;
            for (int c = 0; c < 3; ++c) {
                input[c * plane + idx] = static_cast<float>(row[x][c]) / 255.0f;
            }
        }
    }

    std::vector<int64_t> shape = {1, 3, kNodeInputHeight, kNodeInputWidth};
    Ort::Value holder{nullptr};
    std::vector<int64_t> shape_out;
    if (!runOnce(node, input, shape, holder, &shape_out, error)) {
        return detections;
    }
    if (out_shape != nullptr) *out_shape = shape_out;

    if (shape_out.size() != 3 || shape_out[1] <= 0 || shape_out[2] <= 0) {
        if (error != nullptr) *error = "unexpected node detector output rank";
        return detections;
    }

    // Decode the raw tensor with the shared, testable helper. A different
    // class count means `best.onnx` is not the model this code was written for
    // (upstream `identify_nodes` assumes exactly 7 class channels): reject it
    // loudly instead of silently reading the wrong channels.
    const float* data = holder.GetTensorData<float>();
    detections = decodeNodeOutput(data, shape_out, lb, frame.width, frame.height,
                                  conf_threshold, iou_threshold, classes,
                                  max_score, error);
    return detections;
}

std::string OcrEngine::Impl::benchmarkNodeUnlocked(const FrameView& frame) {
    const auto begin = std::chrono::steady_clock::now();
    std::string json;
    json += "{";
    json += jsonlite::member("engine", jsonlite::quote("aalc_node_detector")) + ",";
    json += jsonlite::member("available", jsonlite::boolean(true)) + ",";
    json += jsonlite::member("input", "[1,3,544,960]") + ",";

    std::string error;
    std::vector<int64_t> out_shape;
    float max_score = 0.0f;
    int classes = 0;
    const std::vector<DetectedNode> nodes =
        runNodeDetectorUnlocked(frame, kNodeScoreThreshold, 0.40f, &error,
                                &out_shape, &max_score, &classes);

    if (!out_shape.empty()) {
        std::string out_dims = "[";
        for (std::size_t i = 0; i < out_shape.size(); ++i) {
            if (i != 0) out_dims += ",";
            out_dims += std::to_string(out_shape[i]);
        }
        out_dims += "]";
        json += jsonlite::member("output_shape", jsonlite::quote(out_dims)) + ",";
    }

    const bool ok = error.empty() || !nodes.empty();
    if (!ok) {
        json += jsonlite::member("ok", "false") + ",";
        json += jsonlite::member("infer_ms",
                                 jsonlite::number(elapsedSince(begin), 3)) + ",";
        json += jsonlite::member("detections", "[]") + ",";
        json += jsonlite::member("detections_count", "0") + ",";
        json += jsonlite::member("error", jsonlite::quote(error));
        json += "}";
        return json;
    }

    json += jsonlite::member("ok", "true") + ",";
    json += jsonlite::member("model", jsonlite::quote("best.onnx")) + ",";
    json += jsonlite::member("infer_ms", jsonlite::number(elapsedSince(begin), 3)) + ",";

    // Full per-node payload for the Android diagnostics UI (and the task
    // runner's debug log). Keys are strings/numbers only, so the app's
    // regex-based `summarizeVision` keeps working unchanged.
    std::string node_json = "[";
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        const DetectedNode& n = nodes[i];
        if (i != 0) node_json += ",";
        node_json += "{" + jsonlite::member("class", jsonlite::quote(n.class_name)) +
                     "," + jsonlite::member("class_id", std::to_string(n.class_id)) +
                     "," + jsonlite::member("score", jsonlite::number(n.score, 4)) +
                     "," + jsonlite::member("x", std::to_string(n.x)) + "," +
                     jsonlite::member("y", std::to_string(n.y)) + "," +
                     jsonlite::member("w", std::to_string(n.w)) + "," +
                     jsonlite::member("h", std::to_string(n.h)) + "," +
                     jsonlite::member("cx", std::to_string(n.cx)) + "," +
                     jsonlite::member("cy", std::to_string(n.cy)) + "}";
    }
    node_json += "]";

    json += jsonlite::member("detections", node_json) + ",";
    // `detections_count` is the compact integer the app's log summary shows;
    // `detections` is the full array (app parse falls back to the array
    // length when the count key is absent, so both orders stay safe).
    json += jsonlite::member("detections_count", std::to_string(nodes.size())) + ",";
    json += jsonlite::member("max_score", jsonlite::number(max_score, 4)) + ",";
    json += jsonlite::member("classes", std::to_string(classes)) + ",";
    json += jsonlite::member("error", jsonlite::quote(error));
    json += "}";
    return json;
}

#endif  // AALC_OCR_READY

OcrEngine::OcrEngine(std::string resource_dir)
    : impl_(std::make_unique<Impl>()) {
    impl_->resource_dir = std::move(resource_dir);
    if (impl_->resource_dir.empty()) impl_->resource_dir = defaultResourceDir();
#if AALC_OCR_READY
    impl_->configureSessionOptions();
#endif
}

OcrEngine::~OcrEngine() = default;

std::string OcrEngine::defaultResourceDir() { return "/data/local/tmp/aalc"; }

bool OcrEngine::available() const { return kOcrReady; }

const std::string& OcrEngine::resourceDir() const { return impl_->resource_dir; }

void OcrEngine::setResourceDir(std::string resource_dir) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->resource_dir = resource_dir.empty() ? defaultResourceDir()
                                               : std::move(resource_dir);
#if AALC_OCR_READY
    // Sessions are bound to the resolved paths: drop them so the next call
    // reloads from the new directory.
    impl_->det = {};
    impl_->rec = {};
    impl_->node = {};
    impl_->keys.clear();
    impl_->keys_loaded = false;
#endif
}

std::string OcrEngine::runOcr(const FrameView& frame, int roi_x, int roi_y,
                              int roi_w, int roi_h) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
#if AALC_OCR_READY
    return impl_->runOcrUnlocked(frame, roi_x, roi_y, roi_w, roi_h);
#else
    (void)frame;
    (void)roi_x;
    (void)roi_y;
    (void)roi_w;
    (void)roi_h;
    std::string json = "{";
    json += jsonlite::member("engine", jsonlite::quote("rapidocr_ppocrv4")) + ",";
    json += jsonlite::member("available", jsonlite::boolean(false)) + ",";
    json += jsonlite::member("ok", "false") + ",";
    json += jsonlite::member("det_ms", "0") + ",";
    json += jsonlite::member("rec_ms", "0") + ",";
    json += jsonlite::member("total_ms", "0") + ",";
    json += jsonlite::member("box_count", "0") + ",";
    json += jsonlite::member("lines", "[]") + ",";
    json += jsonlite::member(
        "error",
        jsonlite::quote("built without AALC_WITH_ONNXRUNTIME/AALC_WITH_OPENCV"));
    json += "}";
    return json;
#endif
}

std::string OcrEngine::benchmarkNodeDetector(const FrameView& frame) {
    std::string json;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
#if AALC_OCR_READY
        json = impl_->benchmarkNodeUnlocked(frame);
#else
        (void)frame;
        json = "{";
        json += jsonlite::member("engine", jsonlite::quote("aalc_node_detector")) + ",";
        json += jsonlite::member("available", jsonlite::boolean(false)) + ",";
        json += jsonlite::member("ok", "false") + ",";
        json += jsonlite::member("infer_ms", "0") + ",";
        json += jsonlite::member("detections", "[]") + ",";
        json += jsonlite::member("detections_count", "0") + ",";
        json += jsonlite::member(
            "error",
            jsonlite::quote("built without AALC_WITH_ONNXRUNTIME/AALC_WITH_OPENCV"));
        json += "}";
#endif
    }

    // RFC-001 memory ceiling: a diagnostics pass must not pin `best.onnx`.
    if (release_node_detector_after_benchmark_) {
        const bool released = releaseNodeDetector();
        if (json.size() > 2 && json.back() == '}') {
            json.insert(json.size() - 1,
                        "," + jsonlite::member("session_released",
                                                jsonlite::boolean(released)));
        }
    }
    return json;
}

std::vector<DetectedNode> OcrEngine::detectNodes(const FrameView& frame,
                                                 float conf_threshold,
                                                 float iou_threshold) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
#if AALC_OCR_READY
    std::string error;
    return impl_->runNodeDetectorUnlocked(frame, conf_threshold, iou_threshold,
                                          &error, nullptr, nullptr, nullptr);
#else
    (void)frame;
    (void)conf_threshold;
    (void)iou_threshold;
    return {};
#endif
}

bool OcrEngine::releaseNodeDetector() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
#if AALC_OCR_READY
    const bool had_session = impl_->node.session != nullptr;
    impl_->node = {};
    return had_session;
#else
    return false;
#endif
}

void OcrEngine::setReleaseNodeDetectorAfterBenchmark(bool release) {
    release_node_detector_after_benchmark_ = release;
}

}  // namespace aalc
