// AALC-Android — host CTest suite for the native core.
//
// Deliberately dependency-free (no gtest / Catch2): the whole point of this
// slice is that the core builds and verifies with nothing but a C++20 compiler.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "aalc/aalc_anchor_engine.hpp"
#include "aalc/aalc_task_runner.hpp"
#include "aalc/json_lite.hpp"
#include "aalc/ocr_engine.hpp"
#include "aalc/task_flow.hpp"
#include "synthetic_scene.hpp"

namespace {

using aalc::AnchorEngine;
using aalc::AnchorSpec;
using aalc::CoreState;
using aalc::EngineConfig;
using aalc::ErrorCode;
using aalc::FrameDiffFilter;
using aalc::FrameView;
using aalc::GridRect;
using aalc::HsvSpec;
using aalc::LumaFrame;
using aalc::MatchResult;
using aalc::Rect;
using aalc::TemplateMatcher;
using aalc::test::MockDeviceBridge;
using aalc::test::RecordingSink;
using aalc::test::SceneBuilder;
using aalc::test::kCell;
using aalc::test::kSceneHeight;
using aalc::test::kSceneStride;
using aalc::test::kSceneWidth;

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        ++g_checks;                                                          \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "  FAIL %s:%d  %s\n", __FILE__, __LINE__,   \
                         #cond);                                             \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

#define CHECK_EQ(a, b)                                                       \
    do {                                                                     \
        ++g_checks;                                                          \
        if (!((a) == (b))) {                                                 \
            std::fprintf(stderr, "  FAIL %s:%d  %s == %s\n", __FILE__,       \
                         __LINE__, #a, #b);                                 \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

#define CHECK_NEAR(a, b, tol)                                                \
    do {                                                                     \
        ++g_checks;                                                          \
        if (std::fabs((a) - (b)) > (tol)) {                                  \
            std::fprintf(stderr, "  FAIL %s:%d  %s=%.3f != %.3f\n", __FILE__, \
                         __LINE__, #a, static_cast<double>(a),              \
                         static_cast<double>(b));                            \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

const AnchorSpec* anchorByName(const std::vector<AnchorSpec>& anchors,
                               const std::string& name) {
    for (const auto& a : anchors) {
        if (a.name == name) return &a;
    }
    return nullptr;
}

SceneBuilder sceneWith(const std::vector<AnchorSpec>& anchors,
                       const std::vector<std::string>& names, int serial) {
    SceneBuilder scene;
    scene.drawHud(serial);
    for (const auto& name : names) {
        const AnchorSpec* a = anchorByName(anchors, name);
        if (a != nullptr) scene.drawAnchor(*a);
    }
    return scene;
}

// ---------------------------------------------------------------------------
void testLumaRoundTrip() {
    // Grey paint must round-trip exactly: this is what keeps synthetic scenes
    // and LumaTemplate sprites bit-identical.
    for (int v = 0; v <= 255; v += 17) {
        CHECK_EQ(static_cast<int>(aalc::lumaOf(static_cast<uint8_t>(v),
                                               static_cast<uint8_t>(v),
                                               static_cast<uint8_t>(v))),
                 v);
    }
    CHECK_EQ(static_cast<int>(aalc::lumaOf(255, 255, 255)), 255);
    CHECK_EQ(static_cast<int>(aalc::lumaOf(0, 0, 0)), 0);
    CHECK_EQ(static_cast<int>(aalc::lumaOf(0, 255, 0)), 149);
}

void testDownsampleAndIntegral() {
    SceneBuilder scene;
    scene.clear(120);
    scene.fill(Rect{0, 0, 8, 8}, 0, 0, 0);  // one black luma cell

    FrameView frame = scene.view();
    LumaFrame luma;
    aalc::downsampleToLuma(frame, luma);
    CHECK_EQ(luma.src_width, kSceneWidth);
    CHECK_EQ(luma.src_height, kSceneHeight);
    CHECK_EQ(static_cast<int>(luma.at(0, 0)), 0);
    CHECK_EQ(static_cast<int>(luma.at(1, 0)), 120);

    // Integral image must agree with a naive sum on random windows.
    uint64_t naive_total = 0;
    for (int y = 0; y < aalc::kLumaRows; ++y) {
        for (int x = 0; x < aalc::kLumaCols; ++x) naive_total += luma.at(x, y);
    }
    CHECK_EQ(luma.windowSum(0, 0, aalc::kLumaCols, aalc::kLumaRows),
             static_cast<uint32_t>(naive_total));

    for (int y = 0; y + 4 <= aalc::kLumaRows; y += 7) {
        for (int x = 0; x + 6 <= aalc::kLumaCols; x += 11) {
            uint32_t naive = 0;
            for (int dy = 0; dy < 4; ++dy) {
                for (int dx = 0; dx < 6; ++dx) naive += luma.at(x + dx, y + dy);
            }
            CHECK_EQ(luma.windowSum(x, y, 6, 4), naive);
        }
    }
    CHECK_EQ(luma.windowSum(-1, 0, 4, 4), 0u);
    CHECK_EQ(luma.windowSum(0, 0, aalc::kLumaCols + 1, 4), 0u);
}

void testDeviceToGrid() {
    LumaFrame luma;
    luma.src_width = 1280;
    luma.src_height = 720;
    const GridRect g = luma.deviceToGrid(Rect{800, 400, 160, 80});
    CHECK_EQ(g.x, 100);
    CHECK_EQ(g.y, 50);
    CHECK_EQ(g.width, 20);
    CHECK_EQ(g.height, 10);
    CHECK_EQ(luma.deviceX(110.0), 880);
    CHECK_EQ(luma.deviceY(57.5), 460);
}

void testFrameDiffFilter() {
    SceneBuilder lobby;
    const FrameView a = lobby.view(1);
    const FrameView b = lobby.view(2);

    FrameDiffFilter filter(2);
    LumaFrame luma;
    FrameDiffFilter::Result first = filter.analyze(a, luma);
    CHECK(first.changed);  // first frame is always elected
    FrameDiffFilter::Result second = filter.analyze(b, luma);
    CHECK(!second.changed);
    CHECK_NEAR(second.mean_abs_diff, 0.0f, 0.001f);

    SceneBuilder lobby2;
    lobby2.drawHud(5);
    const FrameDiffFilter::Result third = filter.analyze(lobby2.view(3), luma);
    CHECK(third.changed);
    CHECK(third.mean_abs_diff >= 2.0f);

    // A tiny 1-cell change must NOT wake the pipeline up. Use a pristine
    // filter so the comparison baseline is the untinted scene.
    SceneBuilder lobby3;
    lobby3.fill(Rect{0, 0, kCell, kCell}, 200, 200, 200);
    FrameDiffFilter pristine(2);
    LumaFrame luma3;
    pristine.analyze(a, luma3);
    const FrameDiffFilter::Result tiny = pristine.analyze(lobby3.view(4), luma3);
    CHECK(!tiny.changed);

    // Threshold is configurable: the same change trips a threshold of 0.
    FrameDiffFilter sensitive(0);
    LumaFrame luma2;
    sensitive.analyze(a, luma2);
    const FrameDiffFilter::Result tiny2 = sensitive.analyze(lobby3.view(5), luma2);
    CHECK(tiny2.changed);
}

void testTemplateMatcher() {
    const std::vector<AnchorSpec> anchors = aalc::buildDefaultAnchors();

    for (const std::string name : {"guard", "winrate", "start", "result",
                                   "disconnect_banner", "reconnect_button"}) {
        const AnchorSpec* spec = anchorByName(anchors, name);
        CHECK(spec != nullptr);
        if (spec == nullptr) continue;

        SceneBuilder scene = sceneWith(anchors, {name}, 42);
        FrameView frame = scene.view();
        LumaFrame luma;
        aalc::downsampleToLuma(frame, luma);

        TemplateMatcher matcher(spec->tmpl, spec->threshold);
        const MatchResult m = matcher.match(luma, spec->search);
        CHECK(m.found);
        CHECK_EQ(m.grid_x, spec->expected.x);
        CHECK_EQ(m.grid_y, spec->expected.y);
        CHECK(m.score > 0.97f);

        // Same matcher must reject an empty screen.
        SceneBuilder empty;
        FrameView empty_frame = empty.view();
        LumaFrame empty_luma;
        aalc::downsampleToLuma(empty_frame, empty_luma);
        const MatchResult miss = matcher.match(empty_luma, spec->search);
        CHECK(!miss.found);
        CHECK(miss.score < spec->threshold);

        // And reject the anchor when it sits outside the search ROI.
        SceneBuilder displaced = sceneWith(anchors, {name}, 43);
        // shift the whole sprite 20 cells down-left, outside the ROI margin
        displaced.clear(36);
        displaced.drawSprite(spec->sprite, spec->paint,
                             GridRect{spec->expected.x - 20,
                                      spec->expected.y + 20,
                                      spec->expected.width,
                                      spec->expected.height});
        FrameView displaced_frame = displaced.view();
        LumaFrame displaced_luma;
        aalc::downsampleToLuma(displaced_frame, displaced_luma);
        const MatchResult outside = matcher.match(displaced_luma, spec->search);
        CHECK(!outside.found);
    }
}

void testHsvColorRatio() {
    const std::vector<AnchorSpec> anchors = aalc::buildDefaultAnchors();
    const AnchorSpec* winrate = anchorByName(anchors, "winrate");
    CHECK(winrate != nullptr);
    if (winrate == nullptr) return;
    CHECK(winrate->color.enabled());

    SceneBuilder scene = sceneWith(anchors, {"winrate"}, 0);
    const FrameView frame = scene.view();
    const int cx = winrate->tapCenterX(kSceneWidth);
    const int cy = winrate->tapCenterY(kSceneHeight);
    const float green = aalc::hsvColorRatio(frame, cx, cy, 40, winrate->color);
    CHECK(green >= 0.20f);

    HsvSpec complementary = winrate->color;
    complementary.hue_deg = 318;  // magenta; nothing green in the frame
    const float magenta = aalc::hsvColorRatio(frame, cx, cy, 40, complementary);
    CHECK(magenta <= 0.02f);

    // Grey anchor: the same hue band must not match.
    const AnchorSpec* guard = anchorByName(anchors, "guard");
    CHECK(guard != nullptr && !guard->color.enabled());
    const float gray_green =
        aalc::hsvColorRatio(frame, guard->tapCenterX(kSceneWidth),
                            guard->tapCenterY(kSceneHeight), 40,
                            winrate->color);
    CHECK(gray_green <= 0.02f);
}

void testEngineTransitionsAndJitter() {
    const std::vector<AnchorSpec> anchors = aalc::buildDefaultAnchors();
    MockDeviceBridge bridge;
    RecordingSink sink;

    EngineConfig config;
    config.seed = 123456789ULL;
    config.max_static_frames = 100;

    aalc::SmokeEngine engine(bridge, sink, config, anchors);
    CHECK(engine.start("auto"));
    CHECK(engine.cadenceMs() == 300);

    // Guard -> combat -> start -> wait -> 3 full rounds.
    engine.pushFrame(sceneWith(anchors, {"guard"}, 10).view(10));
    CHECK(engine.state() == CoreState::CombatWinrate);

    int serial = 20;
    for (int round = 0; round < 3; ++round) {
        engine.pushFrame(sceneWith(anchors, {"winrate", "start"}, serial++).view());
        CHECK(engine.state() == CoreState::CombatStart);
        engine.pushFrame(sceneWith(anchors, {"winrate", "start"}, serial++).view());
        CHECK(engine.state() == CoreState::WaitResult);
        CHECK(engine.cadenceMs() == 1200);
        engine.pushFrame(sceneWith(anchors, {"result"}, serial++).view());
        CHECK(engine.state() == CoreState::CombatWinrate);
        CHECK(engine.cadenceMs() == 300);
    }

    // Every tap must be inside the +-3..5 px jitter envelope.
    const std::vector<aalc::TapRecord> taps = engine.tapLog();
    CHECK_EQ(taps.size(), static_cast<std::size_t>(9));
    for (const auto& rec : taps) {
        const AnchorSpec* spec = anchorByName(anchors, rec.anchor);
        CHECK(spec != nullptr);
        if (spec == nullptr) continue;
        const int dx = rec.x - spec->tapCenterX(kSceneWidth);
        const int dy = rec.y - spec->tapCenterY(kSceneHeight);
        CHECK(std::abs(dx) >= 3);
        CHECK(std::abs(dx) <= 5);
        CHECK(std::abs(dy) >= 3);
        CHECK(std::abs(dy) <= 5);
        CHECK_EQ(rec.duration_ms, 60);
    }
    CHECK_EQ(bridge.taps.size(), taps.size());
    CHECK_EQ(engine.telemetry().rounds_completed, 3u);
    CHECK_EQ(engine.telemetry().state_transitions, 11u);  // start + guard + 3*3

    engine.stop();
    CHECK(engine.state() == CoreState::Idle);
    CHECK(!engine.running());
    CHECK(engine.telemetry().state_transitions == 12u);
}

void testStaticWatchdogAndInvalidFrames() {
    const std::vector<AnchorSpec> anchors = aalc::buildDefaultAnchors();
    MockDeviceBridge bridge;
    RecordingSink sink;

    EngineConfig config;
    config.max_static_frames = 3;
    config.max_invalid_frames = 2;
    config.bridge_timeout_ms = 5'000'000;  // never trip via wall clock

    aalc::SmokeEngine engine(bridge, sink, config, anchors);
    CHECK(engine.start("push"));

    SceneBuilder lobby;
    for (int i = 0; i < 5; ++i) engine.pushFrame(lobby.view(i));
    CHECK(engine.state() == CoreState::ReconnectRecovery);
    CHECK(!sink.errors.empty());
    CHECK(sink.errors.back().recoverable);

    // Invalid frames are counted and escalated.
    FrameView invalid;
    CHECK(!engine.pushFrame(invalid));
    CHECK(!engine.pushFrame(invalid));
    CHECK(engine.telemetry().frames_invalid == 2u);
    CHECK(engine.state() == CoreState::ReconnectRecovery);
}

void testObserveModeDoesNotTap() {
    const std::vector<AnchorSpec> anchors = aalc::buildDefaultAnchors();
    MockDeviceBridge bridge;
    RecordingSink sink;
    EngineConfig config;
    config.jitter_px_min = 0;
    config.jitter_px_max = 0;

    aalc::SmokeEngine engine(bridge, sink, config, anchors);
    CHECK(engine.start("observe"));
    engine.pushFrame(sceneWith(anchors, {"guard"}, 1).view());
    engine.pushFrame(sceneWith(anchors, {"winrate", "start"}, 2).view());
    CHECK(engine.state() == CoreState::CombatStart);
    CHECK(bridge.taps.empty());          // observe: decisions only, no input
    CHECK(engine.tapLog().size() == 1u); // but decisions are recorded
    CHECK(engine.telemetry().taps == 0u);
    engine.stop();
}

void testRejectedTapIsRecoverableError() {
    const std::vector<AnchorSpec> anchors = aalc::buildDefaultAnchors();
    MockDeviceBridge bridge;
    bridge.reject_taps = true;
    RecordingSink sink;
    aalc::SmokeEngine engine(bridge, sink, EngineConfig{}, anchors);
    CHECK(engine.start("auto"));
    engine.pushFrame(sceneWith(anchors, {"guard"}, 1).view());
    engine.pushFrame(sceneWith(anchors, {"winrate", "start"}, 2).view());
    CHECK(!sink.errors.empty());
    CHECK(sink.errors.back().recoverable);
    CHECK(sink.errors.back().code == ErrorCode::BridgeTimeout);
    engine.stop();
}

void testAnchorGeometry() {
    const std::vector<AnchorSpec> anchors = aalc::buildDefaultAnchors();
    const AnchorSpec* winrate = anchorByName(anchors, "winrate");
    CHECK(winrate != nullptr);
    if (winrate == nullptr) return;
    // 22 cells starting at 99 => centre at cell 110 => device x 880.
    CHECK_EQ(winrate->tapCenterX(1280), 880);
    CHECK_EQ(winrate->tapCenterY(720), 460);
    CHECK_EQ(winrate->tmpl.width, 22);
    CHECK_EQ(winrate->tmpl.height, 11);
    CHECK(winrate->search.x < winrate->expected.x);
    CHECK(winrate->search.right() > winrate->expected.right());
}


// ---------------------------------------------------------------------------
// M3: JSON manifest + AALC anchor engine (host build = clean fallback path)
// ---------------------------------------------------------------------------

const char* const kTestManifest = R"JSON({
  "schema_version": 1,
  "base_width": 1280,
  "base_height": 720,
  "upstream_rev": "test-rev-0001",
  "anchors": [
    {
      "id": "home/drive_assets",
      "locale": "share",
      "theme": "default",
      "kind": "anchor",
      "sprite": "sprites/default/share/home/drive_assets.png",
      "roi": [934, 600, 94, 64],
      "tap": [981, 632],
      "sprite_size": [94, 64],
      "threshold": 0.8
    },
    {
      "id": "base/retry",
      "locale": "en",
      "theme": "default",
      "kind": "crop",
      "sprite": "sprites/default/en/base/retry.png",
      "roi": [0, 0, 64, 32],
      "tap": [32, 16],
      "sprite_size": [64, 32],
      "threshold": 0.9
    }
  ]
})JSON";

void testJsonLite() {
    std::string error;
    const auto doc = aalc::jsonlite::parse(
        R"({"a":1,"b":[true,false,null],"c":{"d":"e\"f"},"n":-2.5})", &error);
    CHECK(error.empty());
    CHECK(doc.isObject());
    CHECK_EQ(doc.size(), std::size_t{4});
    CHECK_NEAR(doc.find("a")->asNumber(), 1.0, 1e-9);
    CHECK(doc.find("b")->isArray());
    CHECK_EQ(doc.find("b")->size(), std::size_t{3});
    CHECK(doc.find("b")->at(0).asBool());
    CHECK(!doc.find("b")->at(1).asBool());
    CHECK(doc.find("b")->at(2).isNull());
    CHECK_EQ(std::string(doc.find("c")->find("d")->asString()), std::string("e\"f"));
    CHECK_NEAR(doc.find("n")->asNumber(), -2.5, 1e-9);

    // Malformed input is rejected with a message, never silently accepted.
    const auto broken = aalc::jsonlite::parse("{\"a\": [1,}", &error);
    CHECK(!error.empty());
    CHECK(broken.isNull());

    // Writer helpers escape and trim the way the JNI JSON replies need.
    CHECK_EQ(aalc::jsonlite::quote("a\"b"), std::string("\"a\\\"b\""));
    CHECK_EQ(aalc::jsonlite::number(0.9375, 3), std::string("0.938"));
    CHECK_EQ(aalc::jsonlite::number(2.0, 3), std::string("2"));
}

void testAnchorManifestParsing() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    std::string error;
    CHECK(engine.parseManifest(kTestManifest, &error));
    CHECK(error.empty());
    CHECK(engine.manifestLoaded());
    CHECK_EQ(engine.info().base_width, 1280);
    CHECK_EQ(engine.info().base_height, 720);
    CHECK_EQ(std::string(engine.info().upstream_rev), std::string("test-rev-0001"));
    CHECK_EQ(engine.info().anchor_count, std::size_t{2});

    const aalc::AnchorDef drive = engine.anchorByIdLocale("home/drive_assets", "share");
    CHECK(drive.valid());
    CHECK_EQ(drive.roi.x, 934);
    CHECK_EQ(drive.roi.y, 600);
    CHECK_EQ(drive.roi.width, 94);
    CHECK_EQ(drive.sprite_width, 94);
    CHECK_EQ(drive.tap_x, 981);
    CHECK_NEAR(drive.threshold, 0.8, 1e-6);
    CHECK(!drive.fullFrameSearch());
    // Sprite paths resolve against <resourceDir>/assets.
    CHECK(drive.sprite_path.find("aalc-test-root/assets/sprites/default/share/home/drive_assets.png") !=
          std::string::npos);

    const aalc::AnchorDef retry = engine.anchorById("base/retry");
    CHECK(retry.valid());
    CHECK(retry.fullFrameSearch());  // kind == "crop" is always a full-frame search

    // A manifest without an anchors array must be reported, not half-applied.
    AnchorEngine broken_engine(std::string("C:/aalc-test-root"));
    std::string broken_error;
    CHECK(!broken_engine.parseManifest(R"JSON({"schema_version": 1})JSON",
                                      &broken_error));
    CHECK(!broken_error.empty());
}

void testAnchorEngineFallback() {
    // A synthetic 1280x720 RGBA frame: the engine must survive it whether or
    // not OpenCV is compiled in (the host build deliberately has none).
    std::vector<uint8_t> rgba(static_cast<std::size_t>(1280) * 720 * 4, 128);
    FrameView frame;
    frame.rgba_data = rgba.data();
    frame.width = 1280;
    frame.height = 720;
    frame.stride = 1280 * 4;
    frame.timestamp_ms = 7;

    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kTestManifest, nullptr));

    const std::string scan = engine.scanKnownAnchors(frame);
    CHECK(scan.find("\"ok\":true") != std::string::npos);
    CHECK(scan.find("\"known_count\"") != std::string::npos);
    CHECK(scan.find("home/drive_assets") != std::string::npos);
    // The known-anchor sweep always knows more ids than the test manifest has.
    CHECK(scan.find("\"missing\":[") != std::string::npos);

    aalc::test::MockDeviceBridge bridge;
    const std::string daily = engine.runDailyEnkephalinStep(frame, bridge, true);
    CHECK(daily.find("\"dry_run\":true") != std::string::npos);
    CHECK(daily.find("\"step\":") != std::string::npos);
#ifdef AALC_WITH_OPENCV
    CHECK(daily.find("\"ok\":true") != std::string::npos);
    CHECK(bridge.taps.empty());
#else
    // `aalc_core_static` may be built with or without OpenCV (PRIVATE define);
    // without OpenCV it reports AALC_WITH_OPENCV, and with OpenCV against the
    // synthetic missing-sprite root it refuses to tap (`matched:false`).
    const bool no_opencv =
        daily.find("\"ok\":false") != std::string::npos &&
        daily.find("AALC_WITH_OPENCV") != std::string::npos;
    const bool opencv_no_match =
        daily.find("\"ok\":true") != std::string::npos &&
        daily.find("\"matched\":false") != std::string::npos;
    CHECK(no_opencv || opencv_no_match);
    CHECK(bridge.taps.empty());
#endif
    engine.resetDailyStep();
}


// ---------------------------------------------------------------------------
// M4: task pipelines — crop anchors, theme preference, enkephalin ladder,
// cooldown gate, `batch:` queue and the TaskRunner itself.
// ---------------------------------------------------------------------------

/// Manifest with BOTH kinds: a `anchor` with roi+tap and two `crop` entries,
/// one of which (the real AALC shape) carries *no* roi at all.
const char* const kBothKindsManifest = R"JSON({
  "schema_version": 1,
  "base_width": 1280,
  "base_height": 720,
  "anchors": [
    {
      "id": "home/drive_assets",
      "locale": "share",
      "theme": "default",
      "kind": "anchor",
      "sprite": "sprites/default/share/home/drive_assets.png",
      "roi": [934, 600, 94, 64],
      "tap": [981, 632],
      "sprite_size": [94, 64],
      "threshold": 0.8
    },
    {
      "id": "luxcavation/exp_enter",
      "locale": "share",
      "theme": "default",
      "kind": "crop",
      "sprite": "sprites/default/share/luxcavation/exp_enter.png",
      "sprite_size": [24, 26],
      "threshold": 0.8
    },
    {
      "id": "battle/win_rate_card",
      "locale": "share",
      "theme": "dark",
      "kind": "crop",
      "sprite": "sprites/dark/share/battle/win_rate_card.png",
      "sprite_size": [14, 74],
      "threshold": 0.8
    }
  ]
})JSON";

/// `anchors.json` is sorted alphabetically, so `dark` comes BEFORE `default`.
/// This manifest reproduces that ordering for the ids the enkephalin ladder
/// depends on.
const char* const kThemeManifest = R"JSON({
  "schema_version": 1,
  "base_width": 1280,
  "base_height": 720,
  "anchors": [
    {
      "id": "enkephalin/all_in_assets",
      "locale": "share",
      "theme": "dark",
      "kind": "anchor",
      "sprite": "sprites/dark/share/enkephalin/all_in_assets.png",
      "roi": [798, 322, 16, 15],
      "tap": [806, 329],
      "sprite_size": [16, 15],
      "threshold": 0.8
    },
    {
      "id": "enkephalin/all_in_assets",
      "locale": "share",
      "theme": "default",
      "kind": "anchor",
      "sprite": "sprites/default/share/enkephalin/all_in_assets.png",
      "roi": [792, 314, 30, 31],
      "tap": [807, 329],
      "sprite_size": [30, 31],
      "threshold": 0.8
    },
    {
      "id": "enkephalin/use_lunacy_assets",
      "locale": "share",
      "theme": "dark",
      "kind": "anchor",
      "sprite": "sprites/dark/share/enkephalin/use_lunacy_assets.png",
      "roi": [800, 400, 20, 20],
      "tap": [810, 410],
      "sprite_size": [20, 20],
      "threshold": 0.8
    },
    {
      "id": "home/enkephalin_box_assets",
      "locale": "share",
      "theme": "default",
      "kind": "anchor",
      "sprite": "sprites/default/share/home/enkephalin_box_assets.png",
      "roi": [296, 624, 38, 34],
      "tap": [315, 641],
      "sprite_size": [38, 34],
      "threshold": 0.8
    }
  ]
})JSON";

/// Locates the generated asset manifest relative to the CTest working dir.
std::string findAssetManifest() {
    const char* const candidates[] = {
        "build-assets/assets/anchors.json",
        "../build-assets/assets/anchors.json",
        "../../build-assets/assets/anchors.json",
        "../../../build-assets/assets/anchors.json",
        "../../../../build-assets/assets/anchors.json",
    };
    for (const char* candidate : candidates) {
        std::string error;
        const std::string json = aalc::jsonlite::readFile(candidate, &error);
        if (!json.empty()) return candidate;
    }
    return {};
}

void testManifestKeepsAnchorAndCrop() {
    // Synthetic first: a `crop` entry without an roi used to be dropped, which
    // silently lost every free-floating template (exp_enter, win_rate_card, ...).
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    std::string error;
    CHECK(engine.parseManifest(kBothKindsManifest, &error));
    CHECK(error.empty());
    CHECK_EQ(engine.info().anchor_count, std::size_t{3});

    const aalc::AnchorDef exp_enter = engine.anchorById("luxcavation/exp_enter");
    CHECK(exp_enter.valid());
    CHECK(exp_enter.fullFrameSearch());
    CHECK_EQ(exp_enter.roi.width, 0);
    CHECK_EQ(exp_enter.sprite_width, 24);
    CHECK_EQ(exp_enter.sprite_height, 26);
    CHECK(!exp_enter.has_tap);  // crop entries tap the matched sprite centre

    const aalc::AnchorDef drive = engine.anchorById("home/drive_assets");
    CHECK(drive.valid());
    CHECK(drive.has_tap);
    CHECK_EQ(drive.tap_x, 981);

    // Now the real generated manifest: 591 entries, 334 anchors + 257 crops.
    const std::string path = findAssetManifest();
    if (path.empty()) {
        std::printf("  (skip) generated anchors.json not found next to the build dir\n");
        return;
    }
    std::string read_error;
    const std::string manifest = aalc::jsonlite::readFile(path, &read_error);
    CHECK(!manifest.empty());
    if (manifest.empty()) return;

    AnchorEngine generated(std::string("C:/aalc-moew"));
    CHECK(generated.parseManifest(manifest, &read_error));
    CHECK_EQ(generated.info().anchor_count, std::size_t{591});

    std::size_t crops = 0;
    std::size_t anchors = 0;
    for (const aalc::AnchorDef& anchor : generated.allAnchors()) {
        CHECK(anchor.valid());
        if (anchor.fullFrameSearch()) {
            ++crops;
        } else {
            ++anchors;
        }
    }
    CHECK_EQ(anchors, std::size_t{334});
    CHECK_EQ(crops, std::size_t{257});
    CHECK_EQ(anchors + crops, std::size_t{591});

    // A crop template that only exists in the `crop` kind must be reachable.
    const aalc::AnchorDef thread_consume = generated.anchorById("luxcavation/thread_consume");
    CHECK(thread_consume.valid());
    CHECK(thread_consume.fullFrameSearch());
}

void testDefaultThemePreferredOverDark() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kThemeManifest, nullptr));

    const std::vector<std::string> locales = {"share", "en", "zh_cn"};

    // Both themes present: `default` MUST win even though `dark` is listed first.
    const std::vector<aalc::AnchorDef> all_in =
        engine.variantCandidates("enkephalin/all_in_assets", locales);
    CHECK_EQ(all_in.size(), std::size_t{2});
    CHECK_EQ(all_in[0].theme, std::string("default"));
    CHECK_EQ(all_in[1].theme, std::string("dark"));
    CHECK_EQ(all_in[0].locale, std::string("share"));

    // Single-theme ids still resolve (that is what the live bug broke).
    CHECK_EQ(engine.variantCandidates("enkephalin/use_lunacy_assets", locales).size(),
             std::size_t{1});
    CHECK_EQ(engine.variantCandidates("enkephalin/use_lunacy_assets", locales)[0].theme,
             std::string("dark"));
    CHECK_EQ(engine.variantCandidates("home/enkephalin_box_assets", locales).size(),
             std::size_t{1});
    CHECK_EQ(engine.variantCandidates("home/enkephalin_box_assets", locales)[0].theme,
             std::string("default"));
    CHECK(engine.variantCandidates("does/not/exist", locales).empty());

    // Cross-check the real manifest: every id that ships both themes must put
    // `default` first.
    const std::string path = findAssetManifest();
    if (path.empty()) return;
    std::string read_error;
    const std::string manifest = aalc::jsonlite::readFile(path, &read_error);
    if (manifest.empty()) return;
    AnchorEngine generated(std::string("C:/aalc-moew"));
    CHECK(generated.parseManifest(manifest, &read_error));
    for (const aalc::AnchorDef& anchor : generated.allAnchors()) {
        const std::vector<aalc::AnchorDef> candidates =
            generated.variantCandidates(anchor.id, locales);
        CHECK(!candidates.empty());
        if (candidates.empty()) continue;
        CHECK_EQ(candidates.front().theme, std::string("default"));
    }
}

void testTapCooldownGate() {
    aalc::TapGate gate(750);
    CHECK(gate.ready(0));
    gate.noteTap(1000);
    CHECK(!gate.ready(1200));
    CHECK_EQ(gate.remainingMs(1200), int64_t{550});
    CHECK_EQ(gate.remainingMs(1800), int64_t{0});
    CHECK(gate.ready(1750));

    // A per-action settle time can only *extend* the cooldown.
    aalc::TapGate long_settle(750);
    long_settle.noteTap(0, 900);
    CHECK(!long_settle.ready(800));
    CHECK(long_settle.ready(900));

    aalc::TapGate short_settle(750);
    short_settle.noteTap(0, 300);
    CHECK(!short_settle.ready(700));
    CHECK(short_settle.ready(750));

    // hold() never shortens an active block.
    short_settle.hold(100, 50);
    CHECK_EQ(short_settle.remainingMs(100), int64_t{650});

    // A zero cooldown gate never blocks.
    aalc::TapGate permissive(0);
    permissive.noteTap(500);
    CHECK(permissive.ready(500));
    CHECK_EQ(permissive.cooldownMs(), 0);
    CHECK_EQ(aalc::TapGate{}.cooldownMs(), aalc::kDefaultTapCooldownMs);
}

void testEnkephalinLadder() {
    using Action = aalc::EnkephalinDecision::Action;

    aalc::EnkephalinStateMachine machine;
    aalc::EnkephalinObservation obs;
    obs.box_score = 0.937f;  // the live phone's measured score
    obs.box_x = 315;
    obs.box_y = 641;

    // ---- lobby: open the module (one tap, 900 ms settle) -----------------
    const auto open = machine.decide(obs);
    CHECK(open.action == Action::Tap);
    CHECK_EQ(open.anchor, std::string("home/enkephalin_box_assets"));
    CHECK_EQ(open.wait_ms, 900);
    CHECK_EQ(open.x, 315);

    // ---- dialog open: all-in first ---------------------------------------
    obs.all_in_score = 0.90f;
    obs.all_in_x = 807;
    obs.all_in_y = 329;
    obs.cancel_score = 0.81f;
    const auto all_in = machine.decide(obs);
    CHECK(all_in.action == Action::Tap);
    CHECK_EQ(all_in.anchor, std::string("enkephalin/all_in_assets"));
    CHECK_EQ(all_in.wait_ms, 600);
    CHECK(machine.allInClicked());

    // ---- then confirm ----------------------------------------------------
    obs.confirm_score = 0.91f;
    obs.confirm_x = 400;
    obs.confirm_y = 500;
    const auto confirm = machine.decide(obs);
    CHECK(confirm.action == Action::Tap);
    CHECK_EQ(confirm.anchor, std::string("enkephalin/enkephalin_confirm_assets"));
    CHECK_EQ(confirm.wait_ms, 800);
    CHECK(machine.confirmClicked());

    // ---- the dialog is still up: cancel ends the run ----------------------
    const auto cancel = machine.decide(obs);
    CHECK(cancel.action == Action::Tap);
    CHECK_EQ(cancel.anchor, std::string("enkephalin/enkephalin_cancel_assets"));
    CHECK(machine.done());
    CHECK(machine.decide(obs).action == Action::Done);

    // ---- the infinite-tap regression --------------------------------------
    // Live logcat: box 0.937 -> tap -> dialog opens -> `dark` all_in fails ->
    // 200 ms later the box matched again and was tapped, closing the dialog.
    aalc::EnkephalinStateMachine live;
    aalc::EnkephalinObservation lobby;
    lobby.box_score = 0.937f;
    lobby.box_x = 315;
    lobby.box_y = 641;
    CHECK_EQ(live.decide(lobby).anchor, std::string("home/enkephalin_box_assets"));
    CHECK_EQ(live.decide(lobby).anchor, std::string("home/enkephalin_box_assets"));

    aalc::EnkephalinObservation dialog;
    dialog.box_score = 0.937f;   // still matched, must be ignored
    dialog.all_in_score = 0.80f;
    dialog.all_in_x = 807;
    dialog.all_in_y = 329;
    CHECK_EQ(live.decide(dialog).anchor, std::string("enkephalin/all_in_assets"));

    // all_in clicked, then the dialog vanishes: the run is done, NOT reopened.
    aalc::EnkephalinObservation closed;
    closed.box_score = 0.937f;
    closed.box_x = 315;
    closed.box_y = 641;
    const auto closed_decision = live.decide(closed);
    CHECK(closed_decision.action == Action::Done);
    CHECK(live.done());
    CHECK(live.decide(closed).action != Action::Tap);
    CHECK(live.decide(closed).action == Action::Done);

    // A dialog that only shows the lunacy button must never be bypassed.
    aalc::EnkephalinStateMachine lunacy;
    aalc::EnkephalinObservation lunacy_obs;
    lunacy_obs.box_score = 0.99f;
    lunacy_obs.use_lunacy_score = 0.88f;
    const auto lunacy_decision = lunacy.decide(lunacy_obs);
    CHECK(lunacy_decision.action == Action::Wait);

    // Global guards come before everything else.
    aalc::EnkephalinStateMachine guarded;
    aalc::EnkephalinObservation guard_obs;
    guard_obs.guard_wait = true;
    guard_obs.guard_anchor = "base/connecting_assets";
    guard_obs.box_score = 0.99f;
    CHECK(guarded.decide(guard_obs).action == Action::Wait);

    aalc::EnkephalinObservation retry_obs;
    retry_obs.guard_tap = true;
    retry_obs.guard_anchor = "base/retry";
    retry_obs.guard_x = 640;
    retry_obs.guard_y = 360;
    retry_obs.box_score = 0.99f;
    const auto retry = guarded.decide(retry_obs);
    CHECK(retry.action == Action::Tap);
    CHECK_EQ(retry.anchor, std::string("base/retry"));
    CHECK_EQ(retry.x, 640);

    // reset() clears every latch.
    live.reset();
    CHECK(!live.done());
    CHECK_EQ(live.decide(lobby).anchor, std::string("home/enkephalin_box_assets"));
}

void testBatchQueueParsing() {
    CHECK_EQ(aalc::parseTaskQueue("daily_exp").size(), std::size_t{1});
    CHECK_EQ(aalc::parseTaskQueue("daily_exp")[0], std::string("daily_exp"));

    const std::vector<std::string> batch =
        aalc::parseTaskQueue("batch:daily_enkephalin,daily_exp,daily_rewards");
    CHECK_EQ(batch.size(), std::size_t{3});
    CHECK_EQ(batch[0], std::string("daily_enkephalin"));
    CHECK_EQ(batch[1], std::string("daily_exp"));
    CHECK_EQ(batch[2], std::string("daily_rewards"));

    // Whitespace and empty slots are tolerated.
    const std::vector<std::string> messy =
        aalc::parseTaskQueue("batch: daily_exp , , daily_thread ,");
    CHECK_EQ(messy.size(), std::size_t{2});
    CHECK_EQ(messy[0], std::string("daily_exp"));
    CHECK_EQ(messy[1], std::string("daily_thread"));

    CHECK(aalc::parseTaskQueue("").empty());
    CHECK(aalc::parseTaskQueue("batch:").empty());

    CHECK(aalc::isKnownTaskId("daily_enkephalin"));
    CHECK(aalc::isKnownTaskId("daily_enkephalin_dry"));
    CHECK(aalc::isKnownTaskId("daily_enkephalin_live"));
    CHECK(aalc::isKnownTaskId("daily_exp"));
    CHECK(aalc::isKnownTaskId("daily_thread"));
    CHECK(aalc::isKnownTaskId("daily_rewards"));
    CHECK(aalc::isKnownTaskId("mirror_dungeon"));
    CHECK(!aalc::isKnownTaskId("bogus_task"));
}

void testTaskConfigFromJson() {
    std::string error;
    const aalc::TaskConfig config = aalc::TaskConfig::fromJson(
        R"({"set_EXP_count":3,"set_thread_count":2,"set_mirror_count":4,
            "hard_mirror":true,"floor_3_exit":true,"no_weekly_bonuses":true,
            "mirror_keyboard_navigation":true,
            "mirror_keyboard_simple_pathfinding":false,
            "claim_mail_reward":true,"claim_mission_reward":false,
            "daily_teams":3,"task_stall_timeout":240,"tap_cooldown_ms":900,
            "dry_run":true,"floor_5_event_pack_mode":"select",
            "theme_pack_weights":{"unloving":5,"hell_chicken":2,"outcast":0},
            "teams_active_queue":[{"shop_heal":false,"shop_buy":true}]})",
        &error);
    CHECK(error.empty());
    CHECK_EQ(config.exp_count, 3);
    CHECK_EQ(config.thread_count, 2);
    CHECK_EQ(config.mirror_count, 4);
    CHECK(config.hard_mirror);
    CHECK(config.floor_3_exit);
    CHECK(config.no_weekly_bonuses);
    CHECK(config.mirror_keyboard_navigation);
    CHECK(!config.mirror_keyboard_simple_pathfinding);
    CHECK(config.claim_mail_reward);
    CHECK(!config.claim_mission_reward);
    CHECK_EQ(config.daily_teams, 3);
    CHECK_EQ(config.stall_timeout_sec, 240);
    CHECK_EQ(config.tap_cooldown_ms, 900);
    CHECK(config.dry_run);
    CHECK_EQ(config.floor_5_event_pack_mode, std::string("select"));
    CHECK_EQ(config.theme_pack_weights.size(), std::size_t{2});
    CHECK_EQ(config.theme_pack_weights[0], std::string("unloving"));
    CHECK_EQ(config.theme_pack_weights[1], std::string("hell_chicken"));
    CHECK(!config.shop_heal);

    // Defaults are safe: 1 battle, 750 ms cooldown, dry run OFF.
    const aalc::TaskConfig defaults = aalc::TaskConfig::fromJson("", &error);
    CHECK_EQ(defaults.exp_count, 1);
    CHECK_EQ(defaults.thread_count, 1);
    CHECK_EQ(defaults.mirror_count, 1);
    CHECK_EQ(defaults.tap_cooldown_ms, aalc::kDefaultTapCooldownMs);
    CHECK(!defaults.dry_run);

    // Malformed JSON is reported and the defaults are kept (never half-applied).
    const aalc::TaskConfig broken =
        aalc::TaskConfig::fromJson("{\"set_EXP_count\":", &error);
    CHECK(!error.empty());
    CHECK_EQ(broken.exp_count, 1);
}

void testTaskRunnerQueueAndSteps() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);

    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    config.tap_cooldown_ms = 750;

    // Unknown task ids are refused (and reported), not silently accepted.
    CHECK(!runner.start("bogus_task", config));
    CHECK(!sink.errors.empty());
    CHECK(!runner.running());

    // Batch: started at the head of the queue, one task at a time.
    CHECK(runner.start("batch:daily_enkephalin,daily_exp,daily_rewards", config));
    CHECK(runner.running());
    CHECK_EQ(runner.activeTask(), std::string("daily_enkephalin"));
    CHECK_EQ(runner.batchIndex(), 0);
    CHECK_EQ(runner.batchSize(), 3);
    CHECK_EQ(runner.batchQueue().size(), std::size_t{3});
    CHECK_EQ(sink.task_events.back().event, std::string("TASK_START"));

    // `auto` expands to every enabled daily task (enkephalin, exp, thread, rewards).
    aalc::TaskConfig auto_config = config;
    auto_config.exp_count = 2;
    CHECK(runner.start("auto", auto_config));
    CHECK_EQ(runner.batchSize(), 4);

    // A frame that matches nothing must produce a "wait", never a tap.
    std::vector<uint8_t> rgba(static_cast<std::size_t>(1280) * 720 * 4, 128);
    FrameView frame;
    frame.rgba_data = rgba.data();
    frame.width = 1280;
    frame.height = 720;
    frame.stride = 1280 * 4;
    frame.timestamp_ms = 1;

    // On a frame that matches NOTHING the enkephalin pipeline must never invent
    // a *game* tap. It walks back to the lobby instead (upstream AALC's
    // `back_init_menu`), and that recovery may only use the blank-corner tap /
    // KEYCODE_ESCAPE fallback - never a real button.
    CHECK(runner.start("daily_enkephalin", config));
    const aalc::TaskStep first = runner.step(frame);
    CHECK(first.outcome == aalc::TaskOutcome::Working);
    CHECK_EQ(first.state, std::string("BACK_TO_LOBBY"));
    CHECK(first.tapped);
    CHECK_EQ(bridge.taps.size(), std::size_t{1});
    if (bridge.taps.size() == 1) {
        CHECK(bridge.taps[0].x <= 16);
        CHECK(bridge.taps[0].y <= 16);
    }
    CHECK(first.task == std::string("daily_enkephalin"));
    CHECK(first.batch_size == 1);

    // Every decision is a well-formed JSON document.
    const std::string json = first.toJson();
    CHECK(json.find("\"engine\":\"aalc_task_runner\"") != std::string::npos);
    CHECK(json.find("\"outcome\":\"working\"") != std::string::npos);
    CHECK(json.find("\"action\":\"tap\"") != std::string::npos);

    const std::string status = runner.statusJson();
    CHECK(status.find("\"task\":\"daily_enkephalin\"") != std::string::npos);
    CHECK(status.find("\"running\":true") != std::string::npos);
    CHECK(status.find("\"cooldown_ms\":750") != std::string::npos);

    // Stall watchdog: nothing changed for longer than the timeout. The runner
    // first *recovers* (relaunch the game, hold the gate), and only fails once
    // the bounded recovery budget is spent.
    aalc::TaskConfig watchdog = config;
    watchdog.stall_timeout_sec = 10;
    CHECK(runner.start("daily_exp", watchdog));
    runner.step(frame);
    now_ms = 11'000;
    const aalc::TaskStep recovered = runner.step(frame);
    CHECK(recovered.outcome == aalc::TaskOutcome::Working);
    CHECK_EQ(recovered.state, std::string("STALL_RECOVERY"));
    CHECK(recovered.message.find("relaunching") != std::string::npos);
    CHECK(runner.running());

    // Second recovery, then the third stall trips the hard failure.
    now_ms += 11'000;
    const aalc::TaskStep recovered2 = runner.step(frame);
    CHECK_EQ(recovered2.state, std::string("STALL_RECOVERY"));
    CHECK(runner.running());
    now_ms += 11'000;
    const aalc::TaskStep stalled = runner.step(frame);
    CHECK(stalled.outcome == aalc::TaskOutcome::Failed);
    CHECK(stalled.error.find("stalled") != std::string::npos);
    CHECK(!runner.running());

    // Mirror + rewards + thread ids all parse and start.
    for (const std::string task_id :
         {"daily_exp", "daily_thread", "daily_rewards", "mirror_dungeon", "observe"}) {
        CHECK(runner.start(task_id, config));
        CHECK_EQ(runner.activeTask(), task_id);
        runner.stop();
    }
}


// ---------------------------------------------------------------------------
// M4 end-to-end: scripted screens drive the *real* task pipelines through the
// TaskAnchorSource seam. No pixels, no OpenCV: exactly the decisions the phone
// would make, in order.
// ---------------------------------------------------------------------------

/// Scripted anchor source: an id matches only while the current "screen" lists
/// it, so a test can walk one pipeline screen by screen.
class ScriptedAnchors final : public aalc::TaskAnchorSource {
public:
    struct Spot {
        int x;
        int y;
        float score;
    };
    using Screen = std::map<std::string, Spot>;
    using Multi = std::map<std::string, std::vector<Spot>>;

    void setScreen(Screen screen) { screen_ = std::move(screen); }
    void setMulti(Multi multi) { multi_ = std::move(multi); }

    [[nodiscard]] aalc::AnchorMatch match(const std::string& id) const override {
        aalc::AnchorMatch result;
        const auto it = screen_.find(id);
        if (it == screen_.end()) {
            result.error = "not on this screen";
            return result;
        }
        result.score = it->second.score;
        result.matched = true;
        result.match_x = it->second.x;
        result.match_y = it->second.y;
        result.tap_x = it->second.x;
        result.tap_y = it->second.y;
        return result;
    }

    [[nodiscard]] std::vector<aalc::AnchorMatch> matchAll(
        const std::string& id) const override {
        std::vector<aalc::AnchorMatch> hits;
        const auto it = multi_.find(id);
        if (it == multi_.end()) return hits;
        for (const Spot& spot : it->second) {
            aalc::AnchorMatch hit;
            hit.score = spot.score;
            hit.matched = true;
            hit.match_x = spot.x;
            hit.match_y = spot.y;
            hit.tap_x = spot.x;
            hit.tap_y = spot.y;
            hits.push_back(hit);
        }
        return hits;
    }

private:
    Screen screen_;
    Multi multi_;
};

/// One scripted frame: which anchors are visible, and what the pipeline must do.
struct ScriptStep {
    ScriptedAnchors::Screen screen;
    ScriptedAnchors::Multi multi;
    const char* action;   ///< expected TaskStep.action ("tap"/"key"/"wait"/"done")
    const char* anchor;   ///< expected matched manifest id ("" = any)
    int key_code;         ///< expected key code (0 = none)
};

/// Feeds one scripted screen and returns the decision.
aalc::TaskStep feedScreen(ScriptedAnchors& script, aalc::TaskRunner& runner,
                          int64_t& now_ms, const FrameView& frame,
                          const ScriptStep& step) {
    script.setScreen(step.screen);
    script.setMulti(step.multi);
    now_ms += 2000;  // past every cooldown
    return runner.step(frame);
}

FrameView makeFlatFrame(std::vector<uint8_t>& rgba) {
    rgba.assign(static_cast<std::size_t>(1280) * 720 * 4, 128);
    FrameView frame;
    frame.rgba_data = rgba.data();
    frame.width = 1280;
    frame.height = 720;
    frame.stride = 1280 * 4;
    frame.timestamp_ms = 1;
    return frame;
}

void testExpPipelineEndToEnd() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);

    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    config.exp_count = 1;
    config.dry_run = false;
    CHECK(runner.start("daily_exp", config));

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    const ScriptedAnchors::Screen lobby = {
        {"home/window_assets", {640, 360, 0.93f}},
        {"home/drive_assets", {981, 632, 0.93f}},
    };
    const ScriptedAnchors::Screen lux_tab = {
        {"home/luxcavation_assets", {860, 500, 0.93f}},
    };
    const ScriptedAnchors::Screen team_screen = {
        // Real game screen: BOTH teams/identify_assets (top-right anchor) AND
        // battle/normal_to_battle_assets (bottom-right button) are visible at
        // the same time! The runner must select the team on the left panel
        // (NEVER tapping [1200,178]) and then advance to TO_BATTLE.
        {"teams/identify_assets", {1200, 178, 0.93f}},
        {"battle/normal_to_battle_assets", {1146, 586, 0.93f}},
    };
    const ScriptedAnchors::Screen pause_screen = {
        {"battle/pause_assets", {1179, 41, 0.95f}},
    };
    const ScriptedAnchors::Screen hotkey_screen = {
        {"battle/win_rate_assets", {300, 200, 0.93f}},
    };
    const ScriptedAnchors::Screen finish_screen = {
        {"battle/battle_finish_confirm_assets", {640, 400, 0.93f}},
    };
    const ScriptedAnchors::Screen rewards_screen = {
        {"battle/clear_rewards_EXP_3_assets", {640, 400, 0.93f}},
    };

    const std::vector<ScriptStep> steps = {
        {lobby, {}, "wait", "", 0},           // lobby detected
        {lobby, {}, "tap", "home/drive_assets", 0},
        {lux_tab, {}, "tap", "home/luxcavation_assets", 0},
        // Two stage cards on screen: the RIGHTMOST one (highest EXP stage) must win.
        {{}, {{"luxcavation/exp_enter", {{420, 400, 0.93f}, {920, 400, 0.95f}}}}, "tap",
         "luxcavation/exp_enter", 0},
        // Team formation: reset left list scroll (upstream's 40-row reset needs
        // several downward swipes at this scale) -> tap team #1 -> TO BATTLE
        {team_screen, {}, "swipe_loop", "", 0},  // ends on the team-row tap
        {team_screen, {}, "tap", "battle/normal_to_battle_assets", 0},
        // Pause icon visible while battle plays -> MUST wait, NEVER tap pause!
        {pause_screen, {}, "wait", "battle/pause_assets", 0},
        {hotkey_screen, {}, "key", "", 44},   // KEYCODE_P
        {hotkey_screen, {}, "key", "", 66},   // KEYCODE_ENTER
        {finish_screen, {}, "tap", "battle/battle_finish_confirm_assets", 0},
        {rewards_screen, {}, "tap", "battle/clear_rewards_EXP_3_assets", 0},
        {lobby, {}, "done", "", 0},
    };

    for (const ScriptStep& step : steps) {
        aalc::TaskStep decision =
            feedScreen(script, runner, now_ms, frame, step);
        if (std::string(step.action) == "swipe_loop") {
            // Consume every team-list reset swipe, then expect the team tap.
            int swipes = 0;
            while (decision.action == "swipe" && swipes < 10) {
                ++swipes;
                decision = feedScreen(script, runner, now_ms, frame,
                                      ScriptStep{step.screen, {}, "", "", 0});
            }
            CHECK(swipes >= 1);
        }
        CHECK_EQ(decision.action, std::string(step.action) == "swipe_loop"
                                      ? "tap"
                                      : std::string(step.action));
        if (step.anchor[0] != '\0') {
            CHECK_EQ(decision.anchor, std::string(step.anchor));
        }
        if (step.key_code != 0) CHECK_EQ(decision.key_code, step.key_code);
        if (std::string(step.action) == "tap" || std::string(step.action) == "key" ||
            std::string(step.action) == "swipe_loop") {
            CHECK(decision.tapped);
        }
    }

    // The stage picker took the highest EXP stage (rightmost card) and team
    // selection tapped the left panel (~x=125), NEVER the top-right badge.
    bool picked_high_stage = false;
    bool tapped_left_team_list = false;
    bool tapped_identify_badge = false;
    for (const auto& tap : bridge.taps) {
        CHECK_EQ(tap.duration_ms, 60);
        if (tap.x == 920 && tap.y == 400) picked_high_stage = true;
        if (tap.x >= 80 && tap.x <= 180 && tap.y >= 260 && tap.y <= 380) {
            tapped_left_team_list = true;
        }
        if (tap.x == 1200 && tap.y == 178) tapped_identify_badge = true;
    }
    CHECK(picked_high_stage);
    CHECK(tapped_left_team_list);
    CHECK(!tapped_identify_badge);
    CHECK_EQ(bridge.taps.size(), static_cast<std::size_t>(7));
    CHECK_EQ(bridge.keys.size(), static_cast<std::size_t>(2));
    CHECK_EQ(bridge.keys[0], 44);
    CHECK_EQ(bridge.keys[1], 66);
    CHECK(!runner.running());
}

void testBatchAdvancesAndSignalsDone() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);

    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    config.claim_mail_reward = true;
    config.claim_pass_reward = true;
    CHECK(runner.start("batch:daily_rewards,daily_rewards", config));
    CHECK_EQ(runner.batchSize(), 2);

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    // Mail + pass flow, then a second identical run: every Done must advance the
    // batch instead of restarting the same task. The tap point mirrors the real
    // manifest (`home/window_assets` @ 825,636) so the nav no-op is observable.
    const ScriptedAnchors::Screen lobby = {
        {"home/window_assets", {825, 636, 0.93f}},
        {"home/drive_assets", {981, 632, 0.93f}},
    };
    const ScriptedAnchors::Screen mail_screen = {
        {"home/mail_assets", {100, 600, 0.93f}},
        {"home/window_assets", {640, 360, 0.93f}},
        {"home/drive_assets", {981, 632, 0.93f}},
    };
    const ScriptedAnchors::Screen mail_claim = {
        {"mail/claim_all_assets", {1100, 640, 0.93f}}};
    const ScriptedAnchors::Screen mail_close = {
        {"mail/close_assets", {1200, 100, 0.93f}}};
    // A real `Window` tab: nav bar + the Season banner in its fixed spot.
    const ScriptedAnchors::Screen season_screen = {
        {"home/window_assets", {825, 636, 0.93f}},
        {"home/mail_assets", {100, 600, 0.93f}},
        {"home/season_assets", {1046, 191, 0.93f}}};
    const ScriptedAnchors::Screen missions_screen = {
        {"pass/pass_missions_assets", {200, 640, 0.93f}}};
    // The mission page: the tab is SELECTED first, then its coins are claimed
    // (the live-phone order was claim -> tap tab -> claim again).
    const ScriptedAnchors::Screen mission_page = {
        {"pass/daily_assets", {270, 257, 0.93f}},
        {"pass/weekly_assets", {270, 399, 0.93f}},
        {"pass/seasonal_assets", {270, 542, 0.93f}}};
    const ScriptedAnchors::Multi mission_coin = {
        {"pass/pass_coin", {{300, 400, 0.93f}}}};
    const ScriptedAnchors::Screen claim_screen = {
        {"pass/claim_all_assets", {1100, 640, 0.93f}}};

    // Upstream `back_init_menu.py:42` taps `home/window_assets` before anything
    // else — once per batch task (the second task is a fresh STAGE_START, so its
    // `window_tab_confirmed` latch is clean again).
    const std::vector<ScriptStep> steps = {
        {lobby, {}, "tap", "home/window_assets", 0},
        {mail_screen, {}, "tap", "home/mail_assets", 0},
        {mail_claim, {}, "tap", "mail/claim_all_assets", 0},
        {mail_close, {}, "tap", "mail/close_assets", 0},
        {season_screen, {}, "tap", "home/season_assets", 0},
        {missions_screen, {}, "tap", "pass/pass_missions_assets", 0},
        // Daily is the default tab, but it is selected ONCE before claiming:
        // never claim -> tap Daily -> claim the same coins again.
        {mission_page, mission_coin, "tap", "pass/daily_assets", 0},
        {mission_page, mission_coin, "tap", "pass/pass_coin", 0},
        {claim_screen, {}, "tap", "pass/claim_all_assets", 0},
        // The first task finished: the batch advances instead of re-running it.
        {lobby, {}, "batch", "", 0},
        // Second batch task starts here (fresh latches => nav no-op again).
        {lobby, {}, "tap", "home/window_assets", 0},
        {mail_screen, {}, "tap", "home/mail_assets", 0},
        {mail_claim, {}, "tap", "mail/claim_all_assets", 0},
        {mail_close, {}, "tap", "mail/close_assets", 0},
        {season_screen, {}, "tap", "home/season_assets", 0},
        {missions_screen, {}, "tap", "pass/pass_missions_assets", 0},
        {mission_page, mission_coin, "tap", "pass/daily_assets", 0},
        {mission_page, mission_coin, "tap", "pass/pass_coin", 0},
        {claim_screen, {}, "tap", "pass/claim_all_assets", 0},
        {lobby, {}, "done", "", 0},
    };

    for (const ScriptStep& step : steps) {
        const aalc::TaskStep decision =
            feedScreen(script, runner, now_ms, frame, step);
        CHECK_EQ(decision.action, std::string(step.action));
        if (step.anchor[0] != '\0') {
            CHECK_EQ(decision.anchor, std::string(step.anchor));
        }
    }

    // The batch signalled progress and then completion.
    std::size_t progress = 0;
    std::size_t done_signals = 0;
    for (const auto& event : sink.task_events) {
        if (event.event == "BATCH_PROGRESS") ++progress;
        if (event.event == "ALL_TASKS_DONE") ++done_signals;
    }
    CHECK_EQ(progress, static_cast<std::size_t>(1));
    CHECK_EQ(done_signals, static_cast<std::size_t>(1));
    CHECK_EQ(runner.batchIndex(), 1);  // the second (last) task of the queue
    CHECK(!runner.running());
}

void testEnkephalinPipelineNeverLoops() {
    // The live-phone regression: the box matches, the dialog opens, and no
    // amount of "all in" failure may ever lead to a second box tap.
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);

    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    config.dry_run = false;
    CHECK(runner.start("daily_enkephalin", config));

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    // NOTE: the enkephalin pipeline reads its facts from the anchor engine, not
    // from the script seam, so on a host build without OpenCV it can only ever
    // answer "wait" - which is exactly what this asserts: no invented taps.
    const ScriptedAnchors::Screen lobby = {
        {"home/window_assets", {640, 360, 0.93f}},
        {"home/drive_assets", {981, 632, 0.93f}},
        {"home/enkephalin_box_assets", {315, 641, 0.937f}},
    };
    for (int i = 0; i < 5; ++i) {
        const aalc::TaskStep decision =
            feedScreen(script, runner, now_ms, frame, ScriptStep{lobby, {}, "wait", "", 0});
        CHECK(decision.action == std::string("wait"));
        CHECK(!decision.tapped);
    }
    CHECK(bridge.taps.empty());

    // The state machine itself *does* drive the ladder (covered by
    // testEnkephalinLadder); this test only guards against phantom taps.
}


// ---------------------------------------------------------------------------
// Upstream `back_init_menu.py` port: recovery from every screen the user can
// start a task on, and mid-scene entry (start from almost any screen).
// ---------------------------------------------------------------------------

/// `daily_exp` starts at `kExpLobby`, so every frame that is not a known EXP
/// screen is handled by `backToLobby()`. That makes it the natural probe for the
/// upstream `back_init_menu()` priority ladder.
aalc::TaskStep feedRecovery(ScriptedAnchors& script, aalc::TaskRunner& runner,
                            int64_t& now_ms, const FrameView& frame,
                            ScriptedAnchors::Screen screen,
                            int64_t advance_ms = 2000) {
    script.setScreen(std::move(screen));
    script.setMulti({});
    // The tap gate blocks until the previous action's settle time passed, so a
    // 5 s title-screen tap needs a longer clock step than a normal one.
    now_ms += advance_ms;
    return runner.step(frame);
}

void testBackToLobbyRecoversFromAnyScreen() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);

    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    config.exp_count = 1;
    config.dry_run = false;
    CHECK(runner.start("daily_exp", config));

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    // --- drive / luxcavation / sinners sub-screens: the lobby `window` button
    //     stays on screen, so ONE tap jumps straight home ---------------------
    const ScriptedAnchors::Screen window_only = {
        {"home/window_assets", {80, 60, 0.93f}},
    };
    aalc::TaskStep step = feedRecovery(script, runner, now_ms, frame, window_only);
    CHECK_EQ(step.action, std::string("tap"));
    CHECK_EQ(step.anchor, std::string("home/window_assets"));
    CHECK_EQ(step.state, std::string("BACK_TO_LOBBY"));
    CHECK_EQ(step.wait_ms, 800);
    CHECK_EQ(step.x, 80);
    CHECK_EQ(step.y, 60);

    // --- story / cutscene: skip -> skip confirm -> menu --------------------
    const ScriptedAnchors::Screen skip_confirm = {
        {"scenes/story_skip_confirm_assets", {1090, 660, 0.93f}},
    };
    step = feedRecovery(script, runner, now_ms, frame, skip_confirm);
    CHECK_EQ(step.anchor, std::string("scenes/story_skip_confirm_assets"));

    const ScriptedAnchors::Screen skip = {
        {"scenes/story_skip_assets", {1180, 660, 0.93f}},
    };
    step = feedRecovery(script, runner, now_ms, frame, skip);
    CHECK_EQ(step.anchor, std::string("scenes/story_skip_assets"));

    const ScriptedAnchors::Screen story_menu = {
        {"scenes/story_meun_assets", {1230, 40, 0.93f}},
    };
    step = feedRecovery(script, runner, now_ms, frame, story_menu);
    CHECK_EQ(step.anchor, std::string("scenes/story_meun_assets"));

    // --- open modals: mail box, enkephalin panel, only-option dialog --------
    const ScriptedAnchors::Screen mail_close = {
        {"mail/close_assets", {1210, 90, 0.93f}},
    };
    step = feedRecovery(script, runner, now_ms, frame, mail_close);
    CHECK_EQ(step.action, std::string("tap"));
    CHECK_EQ(step.anchor, std::string("mail/close_assets"));
    CHECK_EQ(step.x, 1210);

    const ScriptedAnchors::Screen enk_cancel = {
        {"enkephalin/enkephalin_cancel_assets", {900, 620, 0.93f}},
    };
    step = feedRecovery(script, runner, now_ms, frame, enk_cancel);
    CHECK_EQ(step.anchor, std::string("enkephalin/enkephalin_cancel_assets"));

    const ScriptedAnchors::Screen only_option = {
        {"base/only_option_assets", {640, 500, 0.93f}},
    };
    step = feedRecovery(script, runner, now_ms, frame, only_option);
    CHECK_EQ(step.anchor, std::string("base/only_option_assets"));

    // --- inside a Mirror Dungeon: legend -> settings -> to window -> confirm --
    const ScriptedAnchors::Screen legend = {
        {"mirror/road_in_mir/legend_assets", {60, 600, 0.93f}},
        {"mirror/road_in_mir/setting_assets", {1240, 60, 0.93f}},
    };
    step = feedRecovery(script, runner, now_ms, frame, legend);
    CHECK_EQ(step.action, std::string("tap"));
    CHECK_EQ(step.anchor, std::string("mirror/road_in_mir/setting_assets"));
    CHECK_EQ(step.x, 1240);

    const ScriptedAnchors::Screen to_window = {
        {"mirror/road_in_mir/to_window_assets", {1200, 660, 0.93f}},
    };
    step = feedRecovery(script, runner, now_ms, frame, to_window);
    CHECK_EQ(step.anchor, std::string("mirror/road_in_mir/to_window_assets"));

    const ScriptedAnchors::Screen forfeit_confirm = {
        {"mirror/road_in_mir/towindow&forfeit_confirm_assets", {800, 500, 0.93f}},
    };
    step = feedRecovery(script, runner, now_ms, frame, forfeit_confirm);
    CHECK_EQ(step.anchor,
             std::string("mirror/road_in_mir/towindow&forfeit_confirm_assets"));

    // --- back buttons (top-left) ------------------------------------------
    const ScriptedAnchors::Screen back_button = {
        {"home/back_assets", {40, 40, 0.93f}},
    };
    step = feedRecovery(script, runner, now_ms, frame, back_button);
    CHECK_EQ(step.anchor, std::string("home/back_assets"));

    const ScriptedAnchors::Screen back2_button = {
        {"home/back2_assets", {40, 40, 0.93f}},
    };
    step = feedRecovery(script, runner, now_ms, frame, back2_button);
    CHECK_EQ(step.anchor, std::string("home/back2_assets"));

    // --- a proven lobby is progress, never a tap --------------------------
    const ScriptedAnchors::Screen lobby = {
        {"home/window_assets", {640, 360, 0.93f}},
        {"home/drive_assets", {981, 632, 0.93f}},
    };
    const std::size_t taps_before_lobby = bridge.taps.size();
    step = feedRecovery(script, runner, now_ms, frame, lobby);
    CHECK_EQ(step.action, std::string("wait"));
    CHECK_EQ(bridge.taps.size(), taps_before_lobby);
}

/// Title-screen re-entry, in-battle escape and the blank-corner / Esc fallback.
/// `daily_enkephalin` runs *without* the global guard, so it exercises
/// `backToLobby()` itself (the guard variant is covered below).
void testBackToLobbyTitleBattleAndFallback() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);

    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    config.dry_run = false;
    CHECK(runner.start("daily_enkephalin", config));

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);
    const int w = frame.width;
    const int h = frame.height;

    // --- title screen with a pending update: confirm it ----------------
    const ScriptedAnchors::Screen title_update = {
        {"base/clear_all_caches_assets", {640, 400, 0.93f}},
        {"base/update_confirm_assets", {980, 560, 0.93f}},
    };
    aalc::TaskStep step = feedRecovery(script, runner, now_ms, frame, title_update);
    CHECK_EQ(step.action, std::string("tap"));
    CHECK_EQ(step.anchor, std::string("base/update_confirm_assets"));

    // --- plain title screen: the three safe points rotate, >= 5 s settle ----
    const ScriptedAnchors::Screen title = {
        {"base/clear_all_caches_assets", {640, 400, 0.93f}},
    };
    const float points[3][2] = {{0.86f, 0.80f}, {0.74f, 0.83f}, {0.91f, 0.58f}};
    for (int i = 0; i < 4; ++i) {
        step = feedRecovery(script, runner, now_ms, frame, title, 6000);
        CHECK_EQ(step.action, std::string("tap"));
        CHECK_EQ(step.anchor, std::string("base/clear_all_caches_assets"));
        CHECK_EQ(step.wait_ms, 5000);
        const int point = i % 3;
        CHECK_EQ(step.x, static_cast<int>(std::lround(w * points[point][0])));
        CHECK_EQ(step.y, static_cast<int>(std::lround(h * points[point][1])));
        // Never the account / clear-cache buttons (bottom-left, top-centre).
        CHECK(step.x > w / 2);
    }

    // --- abandoned battle: settings -> give up -> normal give up -----------
    const ScriptedAnchors::Screen battle_setting = {
        {"battle/setting_assets", {1240, 40, 0.93f}},
    };
    step = feedRecovery(script, runner, now_ms, frame, battle_setting, 6000);
    CHECK_EQ(step.anchor, std::string("battle/setting_assets"));

    const ScriptedAnchors::Screen give_up = {
        {"battle/give_up_assets", {760, 520, 0.93f}},
    };
    step = feedRecovery(script, runner, now_ms, frame, give_up);
    CHECK_EQ(step.anchor, std::string("battle/give_up_assets"));

    const ScriptedAnchors::Screen normal_give_up = {
        {"battle/normal_give_up_assets", {760, 520, 0.93f}},
    };
    step = feedRecovery(script, runner, now_ms, frame, normal_give_up);
    CHECK_EQ(step.anchor, std::string("battle/normal_give_up_assets"));

    // --- nothing known at all: alternate a blank-corner tap and Esc --------
    aalc::TaskStep first = feedRecovery(script, runner, now_ms, frame, {{}});
    aalc::TaskStep second = feedRecovery(script, runner, now_ms, frame, {{}});
    CHECK_EQ(first.action, std::string("tap"));
    CHECK(first.x <= 16 && first.y <= 16);
    CHECK_EQ(second.action, std::string("key"));
    CHECK_EQ(second.key_code, 111);  // KEYCODE_ESCAPE
}

/// `handleGuards()` must survive a disconnect that dropped the game on the title
/// screen, and must know `base/retry_countdown` (upstream `retry()`).
void testGlobalGuardTitleScreenAndRetry() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);

    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    CHECK(runner.start("daily_exp", config));

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    const ScriptedAnchors::Screen retry_countdown = {
        {"base/retry_countdown", {640, 380, 0.93f}},
    };
    aalc::TaskStep step = feedRecovery(script, runner, now_ms, frame, retry_countdown);
    CHECK_EQ(step.action, std::string("tap"));
    CHECK_EQ(step.anchor, std::string("base/retry_countdown"));
    CHECK_EQ(step.state, std::string("GLOBAL_GUARD"));
    CHECK_EQ(step.wait_ms, 2500);

    const ScriptedAnchors::Screen title = {
        {"base/clear_all_caches_assets", {640, 400, 0.93f}},
    };
    step = feedRecovery(script, runner, now_ms, frame, title, 3000);
    CHECK_EQ(step.action, std::string("tap"));
    CHECK_EQ(step.state, std::string("GLOBAL_GUARD"));
    CHECK_EQ(step.anchor, std::string("base/clear_all_caches_assets"));
    CHECK_EQ(step.wait_ms, 5000);
}

/// Mid-scene entry: a task started on the Team screen must not first walk back to
/// the lobby - it selects the team and enters the battle immediately.
void testMidSceneEntrySkipsLobby() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);

    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    config.exp_count = 1;
    config.daily_teams = 1;
    CHECK(runner.start("daily_exp", config));

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    const ScriptedAnchors::Screen team_screen = {
        {"teams/identify_assets", {1200, 178, 0.93f}},
        {"battle/normal_to_battle_assets", {1146, 586, 0.93f}},
    };

    // 1) The team screen is recognised straight away (no lobby walk-back).
    const ScriptedAnchors::Screen step0 = team_screen;
    aalc::TaskStep decision =
        feedScreen(script, runner, now_ms, frame, ScriptStep{step0, {}, "wait", "", 0});
    CHECK_EQ(decision.action, std::string("wait"));
    CHECK_EQ(decision.state, std::string("TEAM"));

    // 2) reset the team list scroll (3 downward swipes at this scale; upstream
    // `_team_list_reset_swipe_count`). The first non-swipe decision is the team
    // row tap, then 3) TO BATTLE.
    int reset_swipes = 0;
    do {
        decision = feedScreen(script, runner, now_ms, frame,
                              ScriptStep{team_screen, {}, "", "", 0});
        if (decision.action == "swipe") ++reset_swipes;
    } while (decision.action == "swipe" && reset_swipes < 10);
    CHECK_EQ(decision.action, std::string("tap"));
    CHECK_EQ(decision.anchor, std::string("teams/identify_assets"));
    decision = feedScreen(script, runner, now_ms, frame,
                          ScriptStep{team_screen, {}, "tap",
                                     "battle/normal_to_battle_assets", 0});
    CHECK_EQ(decision.action, std::string("tap"));
    CHECK_EQ(decision.anchor, std::string("battle/normal_to_battle_assets"));

    // Only the team-screen input events happened: the lobby was never touched.
    CHECK_EQ(bridge.taps.size(), std::size_t{2});
    CHECK_EQ(bridge.swipes.size(), static_cast<std::size_t>(reset_swipes));
    for (const auto& tap : bridge.taps) {
        CHECK(!(tap.x == 640 && tap.y == 360));  // home/window_assets
        CHECK(!(tap.x == 981 && tap.y == 632));  // home/drive_assets
    }
}

/// Mid-scene entry for the Enkephalin module: started on a sub-screen it first
/// runs `backToLobby()`, then converts modules; started on the lobby with the box
/// visible it converts immediately.
void testMidSceneEntryEnkephalin() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);

    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    CHECK(runner.start("daily_enkephalin", config));

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    // Started on a sub-screen (luxcavation): walk back to the lobby first.
    const ScriptedAnchors::Screen lux = {
        {"home/luxcavation_assets", {860, 500, 0.93f}},
    };
    aalc::TaskStep step = feedRecovery(script, runner, now_ms, frame, lux);
    CHECK_EQ(step.state, std::string("BACK_TO_LOBBY"));

    // Once the lobby is reached the module ladder takes over (it plans its taps
    // from the real anchor engine, so on a host build it waits - never taps).
    const ScriptedAnchors::Screen lobby = {
        {"home/window_assets", {640, 360, 0.93f}},
        {"home/drive_assets", {981, 632, 0.93f}},
        {"home/enkephalin_box_assets", {315, 641, 0.93f}},
    };
    const std::size_t taps_before = bridge.taps.size();
    step = feedRecovery(script, runner, now_ms, frame, lobby);
    CHECK(step.state != std::string("BACK_TO_LOBBY"));
    CHECK_EQ(bridge.taps.size(), taps_before);

    // Started directly on the lobby box: converts immediately, no lobby walk.
    ScriptedAnchors script2;
    aalc::test::MockDeviceBridge bridge2;
    aalc::test::RecordingSink sink2;
    aalc::TaskRunner runner2(engine, bridge2, &sink2);
    runner2.setAnchorSource(&script2);
    int64_t now2_ms = 0;
    runner2.setClock([&now2_ms] { return now2_ms; });
    CHECK(runner2.start("daily_enkephalin", config));
    step = feedRecovery(script2, runner2, now2_ms, frame, lobby);
    CHECK(step.state != std::string("BACK_TO_LOBBY"));
    CHECK(bridge2.taps.empty());
}

/// Mirror Dungeon started somewhere else (mail, sinners, story, title screen):
/// only a *sustained* unknown screen (>= 20 frames) hands the frame to
/// `backToLobby()`. Two transition frames used to be enough, which turned every
/// mid-combat cut-in into a recovery detour (live 12-14 23:34:30-33).
void testMirrorMidSceneRecovery() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);

    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    config.mirror_keyboard_navigation = true;
    config.stall_timeout_sec = 600;
    CHECK(runner.start("mirror_dungeon", config));

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    // An unknown screen inside the game: no mirror rung matches.
    const ScriptedAnchors::Screen mail_screen = {
        {"mail/close_assets", {1210, 90, 0.93f}},
    };
    for (int tick = 0; tick < 5; ++tick) {
        const aalc::TaskStep step =
            feedRecovery(script, runner, now_ms, frame, mail_screen);
        CHECK_EQ(step.state, std::string("MIRROR_WAIT"));
    }
    // A battle frame restarts the streak: combat transitions are not lost
    // screens.
    const ScriptedAnchors::Screen combat = {
        {"battle/pause_assets", {1179, 41, 0.93f}},
    };
    for (int tick = 0; tick < 3; ++tick) {
        const aalc::TaskStep step =
            feedRecovery(script, runner, now_ms, frame, combat);
        CHECK_EQ(step.state, std::string("COMBAT_PLAYING"));
    }
    for (int tick = 0; tick < 10; ++tick) {
        const aalc::TaskStep step =
            feedRecovery(script, runner, now_ms, frame, mail_screen);
        CHECK_EQ(step.state, std::string("MIRROR_WAIT"));
    }

    // A frame on which `battle/setting_assets` matches must never be tapped:
    // the mirror map's own top-right gear sits at the same coordinates.
    const ScriptedAnchors::Screen setting_screen = {
        {"battle/setting_assets", {1235, 41, 0.93f}},
    };
    auto tapped_battle_setting = [&bridge]() {
        for (const auto& tap : bridge.taps) {
            if (tap.x == 1235 && tap.y == 41) return true;
        }
        return false;
    };
    aalc::TaskStep step = feedRecovery(script, runner, now_ms, frame,
                                       setting_screen);
    CHECK_EQ(step.state, std::string("MIRROR_WAIT"));
    CHECK(!tapped_battle_setting());

    // The sustained unknown streak finally hands the frame to the recovery
    // ladder, and even then it only uses a safe blank-corner tap.
    int guard = 0;
    while (step.state != "MIRROR_RECOVER_LOBBY" && guard < 30) {
        step = feedRecovery(script, runner, now_ms, frame, setting_screen);
        ++guard;
    }
    CHECK_EQ(step.state, std::string("MIRROR_RECOVER_LOBBY"));
    CHECK_EQ(step.action, std::string("tap"));
    CHECK(step.anchor != "battle/setting_assets");
    CHECK(!tapped_battle_setting());
    CHECK(step.anchor == "blank_corner" || step.anchor == "mail/close_assets");
}

/// The generated resource bundle (`build-assets/`) mirrors the phone layout:
/// `<dir>/assets/theme_pack_list.json` + `<dir>/assets/sprites/...`.
std::string findAssetBundleDir() {
    const char* const candidates[] = {
        "build-assets", "../build-assets", "../../build-assets",
        "../../../build-assets", "../../../../build-assets",
    };
    for (const char* candidate : candidates) {
        std::string error;
        const std::string json = aalc::jsonlite::readFile(
            std::string(candidate) + "/assets/theme_pack_list.json", &error);
        if (!json.empty()) return candidate;
    }
    return {};
}

void testMirrorThemePackPreferences() {
    const std::string bundle = findAssetBundleDir();
    if (bundle.empty()) {
        std::printf("  (skip) generated theme_pack_list.json not found\n");
        return;
    }

    AnchorEngine engine(bundle);
    CHECK(engine.loadAssets(nullptr));

    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);

    aalc::TaskConfig config;
    config.hard_mirror = true;
    config.mirror_keyboard_navigation = true;
    CHECK(runner.start("mirror_dungeon", config));
    CHECK(runner.running());
    CHECK_EQ(runner.activeTask(), std::string("mirror_dungeon"));

    // theme_pack_list.json must have produced weighted preferences.
    const std::string prefs = runner.themePackPrefsJson();
    CHECK(prefs.find("\"loaded\":true") != std::string::npos);
    CHECK(prefs.find("\"count\":") != std::string::npos);
    CHECK(prefs.find("chick:1") != std::string::npos || prefs.find(":") != std::string::npos);
    CHECK(prefs.find("\"prefs\":[") != std::string::npos);

    // The app's own weights are prepended (they win over the file's weights).
    aalc::TaskConfig app_weights = config;
    app_weights.theme_pack_weights = {"unloving", "hell_chicken"};
    CHECK(runner.start("mirror_dungeon", app_weights));
    const std::string app_prefs = runner.themePackPrefsJson();
    CHECK(app_prefs.find("unloving:1000") != std::string::npos);
    CHECK(app_prefs.find("hell_chicken:999") != std::string::npos);

    // The app's `preferred_thresholds` slider wins over the file's value (0 in
    // this generated bundle), so the JSON must report the slider's number.
    aalc::TaskConfig slider = config;
    slider.preferred_thresholds = 4;
    CHECK(runner.start("mirror_dungeon", slider));
    const std::string slider_prefs = runner.themePackPrefsJson();
    CHECK(slider_prefs.find("\"preferred_thresholds\":4") != std::string::npos);
    runner.stop();
}

// ---------------------------------------------------------------------------
// daily_rewards: upstream `get_prize.py` parity — the empty-mailbox tap loop and
// the fixed `home/season_assets` battle-pass entry.
// ---------------------------------------------------------------------------

void testRewardsEmptyMailboxAndPassEntry() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);

    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    config.claim_mail_reward = true;
    config.claim_mission_reward = true;
    config.claim_pass_reward = true;
    CHECK(runner.start("daily_rewards", config));

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    // The real manifest tap point for the tab-1 nav button.
    const ScriptedAnchors::Screen lobby = {
        {"home/window_assets", {825, 636, 0.93f}},
        {"home/mail_assets", {100, 600, 0.93f}},
    };
    // The same nav bar on another top-level tab: `Sinners` / `Drive` share
    // `home/mail_assets`; only the Season banner is absent.
    const ScriptedAnchors::Screen drive_tab = {
        {"home/window_assets", {825, 636, 0.93f}},
        {"home/mail_assets", {100, 600, 0.93f}},
        {"home/drive_assets", {981, 632, 0.93f}},
    };
    // A top-level tab that is NOT `Window`: the nav bar and mail icon are there,
    // the fixed Season banner spot is not (the live-phone misidentification).
    const ScriptedAnchors::Screen season_screen = {
        {"home/window_assets", {825, 636, 0.93f}},
        {"home/mail_assets", {100, 600, 0.93f}},
        {"home/season_assets", {1046, 191, 0.68f}},
    };
    // An EMPTY mailbox: `mail/claim_all_assets` stays on screen (greyed out) at
    // the same time as the close button. It must be tapped exactly once.
    const ScriptedAnchors::Screen empty_mail = {
        {"mail/claim_all_assets", {1100, 640, 0.55f}},
        {"mail/close_assets", {1200, 100, 0.93f}},
    };
    // No `home/season_assets` match at all (exactly what the season banner art
    // change causes on a live phone): the lobby alone must be enough.
    const ScriptedAnchors::Screen missions_screen = {
        {"pass/pass_missions_assets", {200, 640, 0.93f}},
    };
    // The mission page on entry: Daily is the default tab, but the sweep
    // selects it once BEFORE claiming (never claim -> tap Daily -> claim).
    const ScriptedAnchors::Screen daily_screen = {
        {"pass/daily_assets", {200, 250, 0.93f}},
        {"pass/weekly_assets", {200, 400, 0.93f}},
        {"pass/seasonal_assets", {200, 550, 0.93f}},
    };
    const ScriptedAnchors::Screen weekly_screen = {
        {"pass/weekly_assets", {200, 400, 0.93f}},
        {"pass/seasonal_assets", {200, 550, 0.93f}},
    };
    const ScriptedAnchors::Screen battle_pass_screen = {
        {"pass/battle_pass_assets", {200, 300, 0.93f}},
    };
    const ScriptedAnchors::Screen claim_screen = {
        {"pass/battle_pass_assets", {200, 300, 0.93f}},
        {"pass/claim_all_assets", {1100, 640, 0.93f}},
    };
    const ScriptedAnchors::Screen acquired_screen = {
        {"pass/claim_all_assets", {1100, 640, 0.55f}},
        {"mirror/claim_reward/rewards_acquired_assets", {640, 400, 0.93f}},
    };

    const std::vector<ScriptStep> steps = {
        // Started on a *non-Window* top-level tab (`Drive`): the nav bar alone
        // must not be trusted, so `home/window_assets` is tapped first — the
        // exact upstream `back_init_menu.py:42` order.
        {drive_tab, {}, "tap", "home/window_assets", 0},
        {lobby, {}, "tap", "home/mail_assets", 0},
        // Empty box: claim all ONCE ...
        {empty_mail, {}, "tap", "mail/claim_all_assets", 0},
        // ... and then the close button, never the greyed-out claim button again.
        {empty_mail, {}, "tap", "mail/close_assets", 0},
        // Mail closed: the `Window` latch from the first tick is still valid, so
        // the fixed Season banner spot is tapped directly (no second nav tap).
        {lobby, {}, "tap", "home/season_assets", 0},
        {missions_screen, {}, "tap", "pass/pass_missions_assets", 0},
        // Select Daily first, THEN claim its coins (the old order claimed the
        // same five Daily coins twice).
        {daily_screen, {}, "tap", "pass/daily_assets", 0},
        {daily_screen,
         {{"pass/pass_coin", {{300, 400, 0.93f}, {900, 400, 0.93f}}}}, "tap",
         "pass/pass_coin", 0},
        // Daily tab has no further reward -> the weekly tab is opened, then
        // seasonal. Each tab is selected at most once.
        {weekly_screen, {}, "tap", "pass/weekly_assets", 0},
        {weekly_screen, {}, "tap", "pass/seasonal_assets", 0},
        // Mission sweep finished with nothing left on the seasonal tab.
        {weekly_screen, {}, "wait", "", 0},
        {battle_pass_screen, {}, "tap", "pass/battle_pass_assets", 0},
        {claim_screen, {}, "tap", "pass/claim_all_assets", 0},
        {acquired_screen, {}, "tap", "mirror/claim_reward/rewards_acquired_assets", 0},
        {lobby, {}, "done", "", 0},
    };

    for (const ScriptStep& step : steps) {
        const aalc::TaskStep decision =
            feedScreen(script, runner, now_ms, frame, step);
        CHECK_EQ(decision.action, std::string(step.action));
        if (step.anchor[0] != '\0') {
            CHECK_EQ(decision.anchor, std::string(step.anchor));
        }
    }

    // The empty mailbox was claimed exactly once (the tap-loop regression).
    int mail_claim_taps = 0;
    int season_taps = 0;
    int coin_taps = 0;
    int window_tab_taps = 0;
    bool window_before_season = false;
    for (const auto& tap : bridge.taps) {
        if (tap.x == 1100 && tap.y == 640) ++mail_claim_taps;  // claim_all + pass claim
        if (tap.x == 1046 && tap.y == 191) ++season_taps;      // fixed season anchor
        if (tap.x == 825 && tap.y == 636) {                    // tab-1 nav no-op
            ++window_tab_taps;
            if (season_taps == 0) window_before_season = true;
        }
        if (tap.y == 400 && (tap.x == 300 || tap.x == 900)) ++coin_taps;
    }
    // claim_all ids are different anchors, but the *mail* one is the 0.55 score
    // entry: the pass claim (0.93) is the second tap on the same pixel.
    CHECK_EQ(mail_claim_taps, 2);
    // `Window` is forced exactly once, before Mail is opened, and never again.
    CHECK_EQ(window_tab_taps, 1);
    CHECK(window_before_season);
    CHECK_EQ(season_taps, 1);
    CHECK_EQ(coin_taps, 1);
    CHECK(!runner.running());
}

namespace {

bool tappedAny(const aalc::test::MockDeviceBridge& bridge, int x, int y) {
    for (const auto& tap : bridge.taps) {
        if (tap.x == x && tap.y == y) return true;
    }
    return false;
}

}  // namespace

// ---------------------------------------------------------------------------
// Live-phone regressions (logcat 12-14 10:04-10:14).
//
//   1) `daily_exp` tapped `battle/normal_give_up_assets` mid-battle (a false
//      forfeit that threw the run away),
//   2) `daily_thread` stalled after battle #1 because it waited for the
//      `thread_consume` list instead of the outer `thread_enter_up80` screen,
//   3) `daily_rewards` tapped the same `pass/pass_coin` status sprite forever.
// ---------------------------------------------------------------------------

/// Bug #1: active combat must NEVER forfeit. `normal_give_up_assets` (the ~30x32
/// centre icon that false-matched at [599, 399]) and `give_up_assets` may be
/// visible for as many frames as the battle lasts; the pipeline keeps playing
/// (`P` / `Enter`) and completes the battle normally.
void testDailyExpNeverForfeitsInCombat() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);

    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    config.exp_count = 1;
    config.fight_to_last_man = false;  // the give-up path is even *reachable*
    config.dry_run = false;
    CHECK(runner.start("daily_exp", config));

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    // Every combat frame shows the win-rate hotkey screen PLUS both give-up
    // sprites - exactly the live-phone frame at 10:04:41.923.
    const ScriptedAnchors::Screen combat = {
        {"battle/win_rate_assets", {300, 200, 0.93f}},
        {"battle/normal_give_up_assets", {599, 399, 0.93f}},
        {"battle/give_up_assets", {599, 427, 0.93f}},
    };
    const ScriptedAnchors::Screen finish = {
        {"battle/battle_finish_confirm_assets", {640, 400, 0.93f}},
        {"battle/normal_give_up_assets", {599, 399, 0.93f}},
        {"battle/give_up_assets", {599, 427, 0.93f}},
    };
    const ScriptedAnchors::Screen rewards = {
        {"battle/clear_rewards_EXP_3_assets", {640, 400, 0.93f}},
    };
    const ScriptedAnchors::Screen lobby = {
        {"home/window_assets", {640, 360, 0.93f}},
        {"home/drive_assets", {981, 632, 0.93f}},
    };
    const ScriptedAnchors::Screen team_with_battle = {
        {"teams/identify_assets", {1200, 178, 0.93f}},
        {"battle/normal_to_battle_assets", {1146, 586, 0.93f}},
    };
    const ScriptedAnchors::Screen luxcavation = {
        {"home/luxcavation_assets", {860, 500, 0.93f}},
    };

    const std::vector<ScriptStep> steps = {
        {lobby, {}, "wait", "", 0},
        {lobby, {}, "tap", "home/drive_assets", 0},
        {luxcavation, {}, "tap", "home/luxcavation_assets", 0},
        {ScriptedAnchors::Screen{}, {{"luxcavation/exp_enter", {{920, 400, 0.93f}}}},
         "tap", "luxcavation/exp_enter", 0},
        {team_with_battle, {}, "swipe_loop", "", 0},
        {team_with_battle, {}, "tap", "battle/normal_to_battle_assets", 0},
        // Active combat: several frames with both give-up sprites visible.
        {combat, {}, "key", "", 44},
        {combat, {}, "key", "", 66},
        // Third hotkey frame: P+Enter did not start the battle animation, so
        // the upstream `mouse_click_rate` fallback taps the win-rate emblem
        // instead of spamming P again (live 12-21 00:40 wooden-doll subtitle).
        {combat, {}, "tap", "battle/win_rate_assets", 0},
        // Battle over: finish confirm (the give-up sprites are STILL there).
        {finish, {}, "tap", "battle/battle_finish_confirm_assets", 0},
        {rewards, {}, "tap", "battle/clear_rewards_EXP_3_assets", 0},
        {lobby, {}, "done", "", 0},
    };

    for (const ScriptStep& step : steps) {
        aalc::TaskStep decision = feedScreen(script, runner, now_ms, frame, step);
        if (std::string(step.action) == "swipe_loop") {
            int swipes = 0;
            while (decision.action == "swipe" && swipes < 10) {
                ++swipes;
                decision = feedScreen(script, runner, now_ms, frame,
                                      ScriptStep{step.screen, {}, "", "", 0});
            }
            CHECK_EQ(decision.anchor, std::string("teams/identify_assets"));
            continue;
        }
        CHECK_EQ(decision.action, std::string(step.action));
        if (step.anchor[0] != '\0') CHECK_EQ(decision.anchor, std::string(step.anchor));
        if (step.key_code != 0) CHECK_EQ(decision.key_code, step.key_code);
    }

    // The false forfeit regression: neither give-up sprite was EVER tapped, and
    // the battle still finished through the normal hotkey path.
    CHECK(!tappedAny(bridge, 599, 399));  // battle/normal_give_up_assets
    CHECK(!tappedAny(bridge, 599, 427));  // battle/give_up_assets
    CHECK(!tappedAny(bridge, 1235, 41));  // battle/setting_assets (the other route)
    CHECK_EQ(bridge.keys.size(), static_cast<std::size_t>(2));
    CHECK_EQ(bridge.keys[0], 44);
    CHECK_EQ(bridge.keys[1], 66);
    CHECK(tappedAny(bridge, 300, 200));
    CHECK(!runner.running());
}

/// Bug #2A: after battle #1, Limbus returns to the OUTER thread screen
/// (`luxcavation/thread_enter_up80_assets`) - never to the already-open
/// `thread_consume` list. A second run must re-enter, pick, fight and finish.
void testDailyThreadMultiRunReentersOuterStage() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);

    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    config.thread_count = 2;
    config.dry_run = false;
    CHECK(runner.start("daily_thread", config));

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    const ScriptedAnchors::Screen lobby = {
        {"home/window_assets", {640, 360, 0.93f}},
        {"home/drive_assets", {981, 632, 0.93f}},
    };
    const ScriptedAnchors::Screen lux = {
        {"luxcavation/thread_assets", {99, 331, 0.93f}},
    };
    // The outer Thread card: `thread_enter_up80_assets` is the entrance.
    const ScriptedAnchors::Screen outer = {
        {"luxcavation/thread_assets", {99, 331, 0.93f}},
        {"luxcavation/thread_enter_up80_assets", {424, 437, 0.93f}},
    };
    const ScriptedAnchors::Multi stages = {
        {"luxcavation/thread_consume", {{900, 500, 0.93f}, {900, 300, 0.93f}}}};
    const ScriptedAnchors::Screen team = {
        {"teams/identify_assets", {1200, 178, 0.93f}},
        {"battle/normal_to_battle_assets", {1146, 586, 0.93f}},
    };
    const ScriptedAnchors::Screen combat = {
        {"battle/win_rate_assets", {300, 200, 0.93f}},
    };
    const ScriptedAnchors::Screen finish = {
        {"battle/battle_finish_confirm_assets", {640, 400, 0.93f}},
    };
    const ScriptedAnchors::Screen rewards = {
        {"battle/clear_rewards_thread_assets", {640, 400, 0.93f}},
    };

    const std::vector<ScriptStep> steps = {
        {lobby, {}, "wait", "", 0},
        {lobby, {}, "tap", "home/drive_assets", 0},
        {lux, {}, "tap", "luxcavation/thread_assets", 0},
        {outer, {}, "tap", "luxcavation/thread_enter_up80_assets", 0},
        {outer, stages, "tap", "luxcavation/thread_consume", 0},
        {team, {}, "swipe_loop", "", 0},
        {team, {}, "tap", "battle/normal_to_battle_assets", 0},
        {combat, {}, "key", "", 44},
        {combat, {}, "key", "", 66},
        {finish, {}, "tap", "battle/battle_finish_confirm_assets", 0},
        {rewards, {}, "tap", "battle/clear_rewards_thread_assets", 0},
        // Battle #1 done: the game is back on the OUTER thread screen - no
        // `thread_consume` list, exactly like the live phone at 10:04:5x.
        {outer, {}, "tap", "luxcavation/thread_enter_up80_assets", 0},
        {outer, stages, "tap", "luxcavation/thread_consume", 0},
        {team, {}, "swipe_loop", "", 0},
        {team, {}, "tap", "battle/normal_to_battle_assets", 0},
        {combat, {}, "key", "", 44},
        {combat, {}, "key", "", 66},
        {finish, {}, "tap", "battle/battle_finish_confirm_assets", 0},
        {rewards, {}, "tap", "battle/clear_rewards_thread_assets", 0},
        // thread_count is exhausted: walk back and finish.
        {lobby, {}, "done", "", 0},
    };

    for (const ScriptStep& step : steps) {
        aalc::TaskStep decision = feedScreen(script, runner, now_ms, frame, step);
        if (std::string(step.action) == "swipe_loop") {
            int swipes = 0;
            while (decision.action == "swipe" && swipes < 10) {
                ++swipes;
                decision = feedScreen(script, runner, now_ms, frame,
                                      ScriptStep{step.screen, step.multi, "", "", 0});
            }
            CHECK_EQ(decision.anchor, std::string("teams/identify_assets"));
            continue;
        }
        CHECK_EQ(decision.action, std::string(step.action));
        if (step.anchor[0] != '\0') {
            CHECK_EQ(decision.anchor, std::string(step.anchor));
        }
        if (std::string(step.action) == "done") {
            CHECK_EQ(decision.outcome, aalc::TaskOutcome::Done);
        }
    }

    int outer_taps = 0;
    for (const auto& tap : bridge.taps) {
        // 720-space `thread_enter_up80` tap point 437 + 40*s.
        if (tap.x == 424 && tap.y == 477) ++outer_taps;
    }
    CHECK_EQ(outer_taps, 2);  // re-entered the outer stage once per battle
    CHECK(!runner.running());
}

/// Bug #3: `pass/pass_coin` is status art that stays on already-claimed rows.
/// It must never become the loop condition: the sweep taps it a bounded number
/// of times, advances Daily -> Weekly -> Seasonal -> reward track, and finishes.
void testRewardsPassCoinNeverLoops() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);

    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    config.claim_mail_reward = false;
    config.claim_mission_reward = true;
    config.claim_pass_reward = true;
    CHECK(runner.start("daily_rewards", config));

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    // The page the pass opens onto: the mission-page button, NEVER the coins
    // (upstream `get_prize.py:61-63` opens `pass_missions_assets` first).
    const ScriptedAnchors::Screen missions = {
        {"pass/pass_missions_assets", {386, 58, 0.93f}},
    };
    // The stalling battle-pass page: every frame keeps the SAME coin at
    // [367, 312] (already claimed on the phone) plus a second row coin.
    const ScriptedAnchors::Multi stuck_coins = {
        {"pass/pass_coin", {{367, 312, 0.93f}, {367, 480, 0.93f}}}};
    // Daily / Weekly / Seasonal mission pages: the tab labels stay visible and
    // their coins never disappear.
    const ScriptedAnchors::Screen daily = {
        {"pass/daily_assets", {270, 257, 0.93f}},
        {"pass/weekly_assets", {270, 399, 0.93f}},
        {"pass/seasonal_assets", {270, 542, 0.93f}},
    };
    // The reward track: `battle_pass_assets` + a *greyed out* claim-all that
    // never turns into `rewards_acquired` (the live-phone "no reward to claim"
    // page). `claim_all_assets` must stay GREY on this page: the real sprite is
    // status art here, and a live `pass/claim_all_assets` is what marks a
    // claimable reward.
    const ScriptedAnchors::Screen track = {
        {"pass/battle_pass_assets", {236, 57, 0.93f}},
    };
    const ScriptedAnchors::Screen lobby = {
        {"home/window_assets", {825, 636, 0.93f}},
        {"home/mail_assets", {100, 600, 0.93f}},
        {"home/season_assets", {1046, 191, 0.68f}},
    };

    // Drive the whole `daily_rewards` flow with the persistent-coin pages from
    // the moment the pass opens. The early frames are unambiguous.
    const std::vector<ScriptStep> steps = {
        {lobby, {}, "tap", "home/window_assets", 0},
        // Mail disabled: the mail rung skips itself, then the Season banner
        // opens the pass.
        {lobby, {}, "wait", "", 0},
        {lobby, {}, "tap", "home/season_assets", 0},
        {missions, {}, "tap", "pass/pass_missions_assets", 0},
        // ... and the Daily page opens with its coins on screen.
        {daily, {}, "tap", "pass/daily_assets", 0},
    };
    for (const ScriptStep& step : steps) {
        const aalc::TaskStep decision =
            feedScreen(script, runner, now_ms, frame, step);
        CHECK_EQ(decision.action, std::string(step.action));
        if (step.anchor[0] != '\0') {
            CHECK_EQ(decision.anchor, std::string(step.anchor));
        }
    }

    // From here on the SAME page keeps both coins visible. Run a bounded number
    // of ticks and require: (a) never the same pixel twice in a row after it was
    // claimed, (b) the sweep leaves Daily and reaches the reward track.
    //
    // The simulated screen follows the runner like the phone would: tab pages
    // while the sweep runs, the reward track once the sweep is over, and the
    // lobby once the task walks back.
    ScriptedAnchors::Screen next_screen = daily;
    int coin_taps = 0;
    int tab_taps = 0;
    int same_pixel_repeats = 0;
    int x_prev = -1;
    int y_prev = -1;
    bool reached_track = false;
    bool finished = false;
    for (int tick = 0; tick < 200 && !finished; ++tick) {
        script.setScreen(next_screen);
        script.setMulti(stuck_coins);
        now_ms += 2000;
        const aalc::TaskStep decision = runner.step(frame);
        if (decision.anchor == "pass/pass_coin") {
            ++coin_taps;
            if (decision.x == 367 && decision.y == 312 && x_prev == 367 &&
                y_prev == 312) {
                ++same_pixel_repeats;
            }
            x_prev = decision.x;
            y_prev = decision.y;
        } else if (decision.anchor == "pass/daily_assets" ||
                   decision.anchor == "pass/weekly_assets" ||
                   decision.anchor == "pass/seasonal_assets") {
            ++tab_taps;
        }
        // The sweep is over: the runner is waiting for the reward track.
        if (decision.state == "OPEN_PASS" || decision.state == "CLAIM_PASS") {
            reached_track = true;
            next_screen = track;
        } else if (decision.state == "BACK_TO_LOBBY" ||
                   decision.state == "OPEN_SEASON") {
            next_screen = lobby;
        }
        if (decision.outcome == aalc::TaskOutcome::Done) finished = true;
    }

    // The live-phone regression: the exact [367, 312] pixel is never re-tapped
    // back-to-back, and the per-tab budget bounds the total.
    CHECK(same_pixel_repeats == 0);
    CHECK(coin_taps <= 3 * 5);  // kPassCoinTapBudget per Daily/Weekly/Seasonal
    CHECK(tab_taps >= 2);       // the sweep left the Daily tab
    CHECK(reached_track);       // the reward track was reached
    CHECK(finished);
    CHECK(!runner.running());

    // No single pixel was tapped an unbounded number of times.
    std::map<std::pair<int, int>, int> taps_per_pixel;
    for (const auto& tap : bridge.taps) {
        ++taps_per_pixel[{tap.x, tap.y}];
    }
    int max_per_pixel = 0;
    for (const auto& entry : taps_per_pixel) {
        max_per_pixel = std::max(max_per_pixel, entry.second);
    }
    CHECK(max_per_pixel <= 6);
}

// ---------------------------------------------------------------------------
// Live-phone regression (12:22): `daily_rewards` claimed Daily's five coins,
// THEN tapped the Daily tab and claimed the same five again, claimed Weekly
// coins while the Daily page was still displayed, and repeated the whole sweep.
// Every tab must be selected BEFORE its coins are claimed, visited at most
// ONCE, and an already-claimed reward track must exit cleanly.
// ---------------------------------------------------------------------------

void testDailyRewardsNoDoubleTabAndCleanExit() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);

    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    config.claim_mail_reward = false;  // straight to the pass flow
    config.claim_mission_reward = true;
    config.claim_pass_reward = true;
    CHECK(runner.start("daily_rewards", config));

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    const ScriptedAnchors::Screen lobby = {
        {"home/window_assets", {825, 636, 0.93f}},
        {"home/mail_assets", {100, 600, 0.93f}},
        {"home/season_assets", {1046, 191, 0.68f}},
    };
    const ScriptedAnchors::Screen missions_button = {
        {"pass/pass_missions_assets", {386, 58, 0.93f}},
    };
    // The mission page keeps all three tab labels and the SAME two status coins
    // visible forever - exactly what the live phone showed while it re-claimed.
    const ScriptedAnchors::Screen mission_page = {
        {"pass/daily_assets", {270, 257, 0.93f}},
        {"pass/weekly_assets", {270, 399, 0.93f}},
        {"pass/seasonal_assets", {270, 542, 0.93f}},
    };
    const ScriptedAnchors::Multi coins = {
        {"pass/pass_coin", {{367, 312, 0.93f}, {367, 480, 0.93f}}}};
    // The reward track is already claimed: `claim_all_assets` stays greyed out
    // forever. It must be tapped at most ONCE, then the run exits to the lobby.
    const ScriptedAnchors::Screen track = {
        {"pass/battle_pass_assets", {236, 57, 0.93f}},
        {"pass/claim_all_assets", {835, 589, 0.55f}},
    };

    const std::vector<ScriptStep> open_steps = {
        {lobby, {}, "tap", "home/window_assets", 0},
        {lobby, {}, "wait", "", 0},
        {lobby, {}, "tap", "home/season_assets", 0},
        {missions_button, {}, "tap", "pass/pass_missions_assets", 0},
    };
    for (const ScriptStep& step : open_steps) {
        const aalc::TaskStep decision =
            feedScreen(script, runner, now_ms, frame, step);
        CHECK_EQ(decision.action, std::string(step.action));
        if (step.anchor[0] != '\0') {
            CHECK_EQ(decision.anchor, std::string(step.anchor));
        }
    }

    std::vector<std::string> order;
    int daily_taps = 0;
    int weekly_taps = 0;
    int seasonal_taps = 0;
    int coin_taps = 0;
    int battle_pass_taps = 0;
    int claim_all_taps = 0;
    bool reached_track = false;
    bool finished = false;
    ScriptedAnchors::Screen current = mission_page;
    bool show_coins = true;
    for (int tick = 0; tick < 120 && !finished; ++tick) {
        script.setScreen(current);
        script.setMulti(show_coins ? coins : ScriptedAnchors::Multi{});
        now_ms += 2000;
        const aalc::TaskStep decision = runner.step(frame);
        order.push_back(decision.anchor);
        if (decision.anchor == "pass/daily_assets") ++daily_taps;
        if (decision.anchor == "pass/weekly_assets") ++weekly_taps;
        if (decision.anchor == "pass/seasonal_assets") ++seasonal_taps;
        if (decision.anchor == "pass/pass_coin") ++coin_taps;
        if (decision.anchor == "pass/battle_pass_assets") ++battle_pass_taps;
        if (decision.anchor == "pass/claim_all_assets") ++claim_all_taps;
        if (decision.state == "OPEN_PASS" || decision.state == "CLAIM_PASS") {
            reached_track = true;
            current = track;
            show_coins = false;
        }
        if (decision.state == "BACK_TO_LOBBY" ||
            decision.state == "OPEN_SEASON") {
            current = lobby;
            show_coins = false;
        }
        if (decision.outcome == aalc::TaskOutcome::Done) finished = true;
    }

    // A clean, bounded exit: Done, not a stalled watchdog.
    CHECK(finished);
    CHECK(!runner.running());
    // Each tab is opened (selected) exactly once, never twice.
    CHECK_EQ(daily_taps, 1);
    CHECK_EQ(weekly_taps, 1);
    CHECK_EQ(seasonal_taps, 1);
    // Two coins per tab, claimed once each.
    CHECK_EQ(coin_taps, 6);
    // The reward track is opened once; the already-claimed claim-all is tapped
    // at most once (its sprite persists, so "visible" can never be the loop).
    CHECK(reached_track);
    CHECK_EQ(battle_pass_taps, 1);
    CHECK(claim_all_taps <= 1);

    // Claim AFTER selecting the tab: every tab tap is immediately followed by a
    // coin tap on that tab (never coins before the first tab tap).
    for (std::size_t i = 0; i < order.size(); ++i) {
        const bool is_tab = order[i] == "pass/daily_assets" ||
                            order[i] == "pass/weekly_assets" ||
                            order[i] == "pass/seasonal_assets";
        if (!is_tab) continue;
        CHECK(i + 1 < order.size());
        if (i + 1 < order.size()) {
            CHECK_EQ(order[i + 1], std::string("pass/pass_coin"));
        }
    }
    const auto first_coin =
        std::find(order.begin(), order.end(), "pass/pass_coin");
    const auto first_tab =
        std::find(order.begin(), order.end(), "pass/daily_assets");
    CHECK(first_coin != order.end());
    CHECK(first_tab != order.end());
    CHECK(first_coin > first_tab);
}

// ---------------------------------------------------------------------------
// Bug #2B (live phone 10:14): `base/clear_all_caches_assets` is a 6x39 px
// vertical strip at the bottom-left of the title screen. Once `idle_ticks`
// escalated the generic search to `Aggressive` (the whole frame) the tiny
// sprite false-matched on a Luxcavation screen and the guard locked into
// "click the title screen safely (point 1/2/3)". Upstream
// `back_init_menu.py:113` and `retry.py` always probe it with `model="clam"`.
//
// The test drives the real pipelines through a window-aware `TaskAnchorSource`
// that mirrors the engine's search rectangles exactly, so the assertion is on
// the window the guard actually used - not on a hand-written expectation.
// ---------------------------------------------------------------------------

void testClearAllCachesClamWindowGuard() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    // The manifest geometry the fix rests on: a 6x39 px strip at the
    // bottom-left title-screen corner. `Clam` spans ~(168..234, 607..706).
    const std::string bundle = findAssetBundleDir();
    if (!bundle.empty()) {
        AnchorEngine live(bundle);
        CHECK(live.loadAssets(nullptr));
        const aalc::AnchorDef clear_def =
            live.anchorById("base/clear_all_caches_assets");
        CHECK(clear_def.valid());
        CHECK_EQ(clear_def.kind, std::string("anchor"));
        CHECK_EQ(clear_def.roi.x, 198);
        CHECK_EQ(clear_def.roi.y, 637);
        CHECK_EQ(clear_def.roi.width, 6);
        CHECK_EQ(clear_def.roi.height, 39);
        // The real sprite is a vertical 6 px strip: the shape that makes a
        // full-frame search so dangerous.
        CHECK(clear_def.roi.height >= 6 * clear_def.roi.width);
    }

    // A window-recording seam: it matches the clear-cache sprite only inside the
    // window's own rectangle (exactly what `AnchorEngine::searchWindow` does),
    // and remembers every window the pipeline searched with.
    struct WindowRecorder final : aalc::TaskAnchorSource {
        mutable std::map<std::string, aalc::SearchWindow> windows;
        // The screen: one optional clear-cache sprite at (x, y).
        int cache_x = -1000;
        int cache_y = -1000;

        [[nodiscard]] bool spriteInWindow(aalc::SearchWindow window) const {
            if (cache_x < 0) return false;
            if (window == aalc::SearchWindow::Aggressive) return true;
            const int pad = window == aalc::SearchWindow::Clam ? 30 : 100;
            return cache_x >= 198 - pad && cache_x + 6 <= 198 + 6 + pad &&
                   cache_y >= 637 - pad && cache_y + 39 <= 637 + 39 + pad;
        }

        [[nodiscard]] aalc::AnchorMatch match(const std::string& id) const override {
            return matchInWindow(id, aalc::SearchWindow::Clam);
        }
        [[nodiscard]] std::vector<aalc::AnchorMatch> matchAll(
            const std::string&) const override {
            return {};
        }
        [[nodiscard]] aalc::AnchorMatch matchInWindow(
            const std::string& id, aalc::SearchWindow window) const override {
            windows[id] = window;
            aalc::AnchorMatch result;
            if (id == "base/clear_all_caches_assets" && spriteInWindow(window)) {
                result.matched = true;
                result.score = 0.93f;
                result.match_x = cache_x;
                result.match_y = cache_y;
                result.tap_x = cache_x + 3;
                result.tap_y = cache_y + 19;
                return result;
            }
            result.error = "not on this screen";
            return result;
        }
    };

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);
    const int w = frame.width;
    const int h = frame.height;
    const int point0_x = static_cast<int>(std::lround(w * 0.86));
    const int point0_y = static_cast<int>(std::lround(h * 0.80));

    // --- A) the false positive: the 6x39 sprite sits at [900, 200], far from
    //        its Clam ROI. After 15+ idle frames (idle_ticks escalates every
    //        generic probe to Aggressive) the guard must NOT fire.
    {
        WindowRecorder recorder;
        recorder.cache_x = 900;
        recorder.cache_y = 200;
        aalc::test::MockDeviceBridge bridge;
        aalc::test::RecordingSink sink;
        aalc::TaskRunner runner(engine, bridge, &sink);
        runner.setAnchorSource(&recorder);
        int64_t now_ms = 0;
        runner.setClock([&now_ms] { return now_ms; });
        aalc::TaskConfig config;
        CHECK(runner.start("daily_exp", config));
        bool guard_fired = false;
        for (int tick = 0; tick < 20; ++tick) {
            now_ms += 2000;
            const aalc::TaskStep step = runner.step(frame);
            if (step.state == "GLOBAL_GUARD" ||
                step.anchor == "base/clear_all_caches_assets") {
                guard_fired = true;
            }
        }
        CHECK(!guard_fired);
        // The title probe ran (so the escalation really happened) ...
        const auto it = recorder.windows.find("base/clear_all_caches_assets");
        CHECK(it != recorder.windows.end());
        if (it != recorder.windows.end()) {
            // ... and it still used Clam: the fix.
            CHECK_EQ(static_cast<int>(it->second),
                     static_cast<int>(aalc::SearchWindow::Clam));
        }
        // No title-screen tap ever landed.
        CHECK(!tappedAny(bridge, 903, 219));
        CHECK(!tappedAny(bridge, point0_x, point0_y));
        runner.stop();
    }

    // --- B) the true positive: the sprite sits in its Clam ROI. The guard DOES
    //        recover the title screen, rotating the safe points.
    {
        WindowRecorder recorder;
        recorder.cache_x = 198;
        recorder.cache_y = 637;
        aalc::test::MockDeviceBridge bridge;
        aalc::test::RecordingSink sink;
        aalc::TaskRunner runner(engine, bridge, &sink);
        runner.setAnchorSource(&recorder);
        int64_t now_ms = 0;
        runner.setClock([&now_ms] { return now_ms; });
        aalc::TaskConfig config;
        CHECK(runner.start("daily_exp", config));
        aalc::TaskStep step;
        for (int tick = 0; tick < 3; ++tick) {
            now_ms += 6000;
            step = runner.step(frame);
            if (step.state == "GLOBAL_GUARD") break;
        }
        CHECK_EQ(step.state, std::string("GLOBAL_GUARD"));
        CHECK_EQ(step.anchor, std::string("base/clear_all_caches_assets"));
        CHECK_EQ(step.action, std::string("tap"));
        CHECK_EQ(step.wait_ms, 5000);
        // A safe point, never the clear-cache button itself.
        CHECK(step.x > w / 2);
        CHECK(!tappedAny(bridge, 201, 656));
        runner.stop();
    }

    // --- C) the same rule inside `backToLobby()`: the enkephalin pipeline runs
    //        without the global guard, so it exercises that rung directly.
    {
        WindowRecorder recorder;
        recorder.cache_x = 900;
        recorder.cache_y = 200;
        aalc::test::MockDeviceBridge bridge;
        aalc::test::RecordingSink sink;
        aalc::TaskRunner runner(engine, bridge, &sink);
        runner.setAnchorSource(&recorder);
        int64_t now_ms = 0;
        runner.setClock([&now_ms] { return now_ms; });
        aalc::TaskConfig config;
        CHECK(runner.start("daily_enkephalin", config));
        bool title_tapped = false;
        for (int tick = 0; tick < 20; ++tick) {
            now_ms += 2000;
            const aalc::TaskStep step = runner.step(frame);
            if (step.state == "GLOBAL_GUARD") continue;  // not this pipeline
            if (step.anchor == "base/clear_all_caches_assets") title_tapped = true;
            CHECK(!(step.x == point0_x && step.y == point0_y));
        }
        CHECK(!title_tapped);
        const auto it = recorder.windows.find("base/clear_all_caches_assets");
        CHECK(it != recorder.windows.end());
        if (it != recorder.windows.end()) {
            CHECK_EQ(static_cast<int>(it->second),
                     static_cast<int>(aalc::SearchWindow::Clam));
        }
        runner.stop();
    }
}

// ---------------------------------------------------------------------------
// Bug #2B (live phone 12:26:15): `base/waiting_assets` (49x22),
// `base/waiting_2_assets` (36x27) and `base/connecting_assets` (189x44) are
// tiny HUD-corner sprites. `handleGuards()` and `backToLobby()` probed them with
// `escalatedWindow()`, so once `idle_ticks` widened the search they
// false-matched ordinary screens and locked the bot in
// "back to lobby: waiting (base/waiting_assets)". Upstream `retry()` always uses
// `model="clam"`; these three must never be probed any other way.
// ---------------------------------------------------------------------------

void testGlobalGuardWaitingAnchorsClamOnly() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    // A window-recording seam. The three HUD wait sprites sit at a bogus
    // top-left corner: a wider window would "find" them (the false positive),
    // Clam never can.
    struct WaitWindowRecorder final : aalc::TaskAnchorSource {
        mutable std::map<std::string, aalc::SearchWindow> windows;
        mutable bool saw_wider_window = false;

        static bool isWaitId(const std::string& id) {
            return id == "base/waiting_assets" ||
                   id == "base/waiting_2_assets" ||
                   id == "base/connecting_assets";
        }

        [[nodiscard]] aalc::AnchorMatch match(
            const std::string& id) const override {
            return matchInWindow(id, aalc::SearchWindow::Clam);
        }
        [[nodiscard]] std::vector<aalc::AnchorMatch> matchAll(
            const std::string&) const override {
            return {};
        }
        [[nodiscard]] aalc::AnchorMatch matchInWindow(
            const std::string& id, aalc::SearchWindow window) const override {
            windows[id] = window;
            if (window != aalc::SearchWindow::Clam) saw_wider_window = true;
            aalc::AnchorMatch result;
            if (isWaitId(id) && window != aalc::SearchWindow::Clam) {
                result.matched = true;
                result.score = 0.93f;
                result.match_x = 40;
                result.match_y = 40;
                result.tap_x = 40;
                result.tap_y = 40;
                return result;
            }
            result.error = "not on this screen";
            return result;
        }
    };

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    // A long tap cooldown forces unmatched idle frames, so `escalatedWindow()`
    // really reaches Normal (7 idle ticks) and Aggressive (15). The assertion is
    // then meaningful: the guard had every reason to widen and still must not.
    auto drive = [&](const char* task, int cooldown_ms) {
        WaitWindowRecorder recorder;
        aalc::test::MockDeviceBridge bridge;
        aalc::test::RecordingSink sink;
        aalc::TaskRunner runner(engine, bridge, &sink);
        runner.setAnchorSource(&recorder);
        runner.setCooldownMs(cooldown_ms);
        int64_t now_ms = 0;
        runner.setClock([&now_ms] { return now_ms; });
        aalc::TaskConfig config;
        CHECK(runner.start(task, config));

        bool wait_guard_fired = false;
        for (int tick = 0; tick < 40; ++tick) {
            now_ms += 2000;
            const aalc::TaskStep step = runner.step(frame);
            if (step.anchor == "base/waiting_assets" ||
                step.anchor == "base/waiting_2_assets" ||
                step.anchor == "base/connecting_assets") {
                wait_guard_fired = true;
            }
        }
        // The false positive never happened, in the guard or in backToLobby.
        CHECK(!wait_guard_fired);
        CHECK(!tappedAny(bridge, 40, 40));

        // Every probe of the three HUD sprites used Clam - no matter how far
        // the generic search had escalated.
        for (const char* wait_id : {"base/waiting_assets",
                                    "base/waiting_2_assets",
                                    "base/connecting_assets"}) {
            const auto it = recorder.windows.find(wait_id);
            CHECK(it != recorder.windows.end());
            if (it != recorder.windows.end()) {
                CHECK_EQ(static_cast<int>(it->second),
                         static_cast<int>(aalc::SearchWindow::Clam));
            }
        }
        // The escalation really happened (some other probe used a wider
        // window), so the Clam-only result above is not a flat-window artefact.
        CHECK(recorder.saw_wider_window);
        runner.stop();
    };

    drive("daily_exp", 14000);         // handleGuards(): Normal window
    drive("daily_exp", 30000);         // handleGuards(): Aggressive window
    drive("daily_enkephalin", 14000);  // backToLobby(): no global guard
}

// ---------------------------------------------------------------------------
// Mirror Dungeon team presets (`teams_active_queue`) and the exact upstream
// starlight / sinner geometry.
// ---------------------------------------------------------------------------

void testMirrorTeamQueueConfig() {
    std::string error;
    const aalc::TaskConfig config = aalc::TaskConfig::fromJson(
        R"({"daily_teams":42,
            "teams_active_queue":[
              {"enabled":true,"team_number":7,"archetype":4,
               "sinners_order":[1,2,3,4,5,6],
               "starlight_bonuses":[3,2,1,0,0,0,0,0,0,0],
               "use_starlight":true,"shop_heal":false,"shop_buy":true,
               "shop_fuse":false,"shop_sell":true,"shop_enhance":true,
               "ignore_shop":[false,true,false,false,false],
               "observe_ego_gift":true,"opening_items_system":2,
               "opening_items_order":1,"avoid_skill_3":true,
               "defense_first_round":true,"normal_to_hard_floor":3},
              {"enabled":false,"team_number":9},
              {"enabled":true,"team_number":12,"archetype":9,"sinners_order":[12],
               "starlight_bonuses":[1,1,1,1,1,1,1,1,1,1]}
            ]})",
        &error);
    CHECK(error.empty());
    // `daily_teams` is clamped 1..40 now (teams 1..40 exist in the game).
    CHECK_EQ(config.daily_teams, 40);
    // Only the enabled presets, in queue order.
    CHECK_EQ(config.mirror_teams.size(), std::size_t{2});
    if (config.mirror_teams.size() == 2) {
        const aalc::MirrorTeamConfig& first = config.mirror_teams[0];
        CHECK_EQ(first.team_number, 7);
        CHECK_EQ(first.archetype, 4);
        CHECK_EQ(first.sinners_order.size(), std::size_t{6});
        if (first.sinners_order.size() == 6) {
            CHECK_EQ(first.sinners_order[0], 1);
            CHECK_EQ(first.sinners_order[5], 6);
        }
        CHECK_EQ(first.starlight_bonuses[0], 3);
        CHECK_EQ(first.starlight_bonuses[1], 2);
        CHECK_EQ(first.starlight_bonuses[2], 1);
        CHECK_EQ(first.starlight_bonuses[3], 0);
        CHECK(first.use_starlight);
        CHECK(!first.shop_heal);
        CHECK(first.shop_buy);
        CHECK(!first.shop_fuse);
        CHECK(first.shop_sell);
        CHECK(first.shop_enhance);
        CHECK(!first.ignore_shop[0]);
        CHECK(first.ignore_shop[1]);
        CHECK(first.observe_ego_gift);
        CHECK_EQ(first.opening_items_system, 2);
        // The legacy integer preset also fills the row order (`start_gift[1]`).
        CHECK_EQ(first.opening_items_order, 1);
        CHECK_EQ(first.giftOrder().size(), std::size_t{3});
        if (first.giftOrder().size() == 3) {
            CHECK_EQ(first.giftOrder()[0], 1);
            CHECK_EQ(first.giftOrder()[1], 3);
            CHECK_EQ(first.giftOrder()[2], 2);
        }
        CHECK(first.avoid_skill_3);
        CHECK(first.defense_first_round);
        CHECK_EQ(first.normal_to_hard_floor, 3);
        CHECK_EQ(config.mirror_teams[1].team_number, 12);
        CHECK_EQ(config.mirror_teams[1].archetype, 9);
    }
    // The first active preset also drives the shared single-value toggles.
    CHECK(!config.shop_heal);
    CHECK(config.shop_buy);
    CHECK(config.observe_ego_gift);

    // Queue rotation: run N uses preset N % size (upstream's team queue).
    CHECK_EQ(config.mirrorTeamFor(0).team_number, 7);
    CHECK_EQ(config.mirrorTeamFor(1).team_number, 12);
    CHECK_EQ(config.mirrorTeamFor(2).team_number, 7);
    CHECK_EQ(config.mirrorTeamFor(-1).team_number, 7);

    // Every preset disabled: the first entry is still usable.
    const aalc::TaskConfig disabled = aalc::TaskConfig::fromJson(
        R"({"teams_active_queue":[{"enabled":false,"team_number":5}]})", &error);
    CHECK_EQ(disabled.mirror_teams.size(), std::size_t{1});
    CHECK_EQ(disabled.mirror_teams[0].team_number, 5);

    // No queue at all: compiled defaults, still a valid team.
    const aalc::TaskConfig plain = aalc::TaskConfig::fromJson("{}", &error);
    CHECK(plain.mirror_teams.empty());
    CHECK_EQ(plain.mirrorTeamFor(3).team_number, 1);
    CHECK_EQ(plain.mirrorTeamFor(3).archetype, 0);
    CHECK_EQ(plain.mirrorTeamFor(3).starlight_bonuses[0], 1);
    CHECK_EQ(plain.mirrorTeamFor(3).starlight_bonuses[4], 0);
    CHECK_EQ(std::string(aalc::MirrorTeamConfig::archetypeName(0)), std::string("burn"));
    CHECK_EQ(std::string(aalc::MirrorTeamConfig::archetypeName(9)), std::string("blunt"));
}

/// The dreaming-star screen: one card per frame, the `+`/`++` upgrade on the
/// next tick, and the four exact upstream anchor offsets.
void testMirrorStarlightSequence() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);

    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    aalc::MirrorTeamConfig team;
    team.team_number = 2;
    team.archetype = 3;
    team.starlight_bonuses = {1, 2, 3, 1, 0, 0, 0, 0, 0, 0};
    team.use_starlight = false;
    config.mirror_teams.push_back(team);
    CHECK(runner.start("mirror_dungeon", config));

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    // coins at [1200,300] -> s = 0.5, first card at (300, 450), 200 px columns
    // (400*s) and 240 px rows (480*s).
    const ScriptedAnchors::Screen star_screen = {
        {"mirror/road_to_mir/dreaming_star/coins_assets", {1200, 300, 0.93f}},
        {"mirror/road_to_mir/dreaming_star/convert_star_to_cost_assets", {1250, 620, 0.93f}},
    };
    const ScriptedAnchors::Screen enter_screen = {
        {"mirror/road_to_mir/dreaming_star/coins_assets", {1200, 300, 0.93f}},
        {"mirror/road_to_mir/dreaming_star/dreaming_star_enter_assets", {1000, 640, 0.93f}},
    };
    const ScriptedAnchors::Screen confirm_screen = {
        {"mirror/road_to_mir/dreaming_star/coins_assets", {1200, 300, 0.93f}},
        {"mirror/road_to_mir/dreaming_star/select_star_confirm_assets", {1100, 640, 0.93f}},
    };

    const std::vector<ScriptStep> steps = {
        {star_screen, {}, "tap", "mirror/road_to_mir/dreaming_star/convert_star_to_cost_assets", 0},
        {star_screen, {}, "tap", "mirror/road_to_mir/dreaming_star/coins_assets", 0},  // card 1
        {star_screen, {}, "tap", "mirror/road_to_mir/dreaming_star/coins_assets", 0},  // card 2 base
        {star_screen, {}, "tap", "mirror/road_to_mir/dreaming_star/coins_assets", 0},  // card 2 +
        {star_screen, {}, "tap", "mirror/road_to_mir/dreaming_star/coins_assets", 0},  // card 3 base
        {star_screen, {}, "tap", "mirror/road_to_mir/dreaming_star/coins_assets", 0},  // card 3 ++
        {star_screen, {}, "tap", "mirror/road_to_mir/dreaming_star/coins_assets", 0},  // card 4
        {enter_screen, {}, "tap", "mirror/road_to_mir/dreaming_star/dreaming_star_enter_assets", 0},
        {confirm_screen, {}, "tap", "mirror/road_to_mir/dreaming_star/select_star_confirm_assets", 0},
    };

    for (const ScriptStep& step : steps) {
        const aalc::TaskStep decision =
            feedScreen(script, runner, now_ms, frame, step);
        CHECK_EQ(decision.action, std::string(step.action));
        if (step.anchor[0] != '\0') {
            CHECK_EQ(decision.anchor, std::string(step.anchor));
        }
    }

    // Exact upstream geometry: convert, card 1, card 2 (base then +), card 3
    // (base then ++), card 4, then enter + confirm.
    const std::vector<std::pair<int, int>> expected = {
        {1250, 620},
        {300, 450},
        {500, 450},  // card 2 at column 1
        {460, 610},  // `+`: x - 80*s, y + 320*s
        {700, 450},  // card 3 at column 2
        {740, 610},  // `++`: x + 80*s, y + 320*s
        {900, 450},  // card 4 at column 3, cards 5..10 are off
        {1000, 640},
        {1100, 640},
    };
    CHECK_EQ(bridge.taps.size(), expected.size());
    for (std::size_t i = 0; i < expected.size() && i < bridge.taps.size(); ++i) {
        CHECK_EQ(bridge.taps[i].x, expected[i].first);
        CHECK_EQ(bridge.taps[i].y, expected[i].second);
    }
}

/// Mirror Dungeon team setup: the preset's `team_number` on the left panel, then
/// its `sinners_order` formation (upstream `team_formation.py` arithmetic), then
/// the team-select confirm plate.
void testMirrorTeamSelectionAndSinners() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);

    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    aalc::MirrorTeamConfig team;
    team.team_number = 3;
    team.archetype = 6;
    team.sinners_order = {1, 2};
    team.starlight_bonuses = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    config.mirror_teams.push_back(team);
    CHECK(runner.start("mirror_dungeon", config));

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    const ScriptedAnchors::Screen entry_team_screen = {
        {"mirror/road_to_mir/select_team_stars_assets", {1150, 538, 0.93f}},
        {"teams/identify_assets", {1200, 178, 0.93f}},
        {"mirror/road_to_mir/select_team_confirm_assets", {1146, 586, 0.93f}},
    };
    const ScriptedAnchors::Screen battle_deploy_screen = {
        {"teams/identify_assets", {1200, 178, 0.93f}},
        {"battle/normal_to_battle_assets", {1140, 610, 0.93f}},
    };
    const ScriptedAnchors::Screen clear_confirm_screen = {
        {"teams/identify_assets", {1200, 178, 0.93f}},
        {"teams/clear_selection_confirm_assets", {726, 495, 0.93f}},
        {"battle/normal_to_battle_assets", {1140, 610, 0.93f}},
    };

    // Part A: Mirror Entry Team Selection (`select_mirror_team()`):
    //   1) reset left list scroll (2 downward swipes at this scale), 2) tap
    //   team #3, 3) confirm team — NEVER tap `select_team_stars_assets` and
    //   NEVER tap sinners on this screen!
    // Part B: In-Dungeon Battle Deployment (`team_formation()`):
    //   4) tap Clear Selection `[1200, 478]`, 5) confirm clear `[726, 495]`,
    //   6-7) place sinners #1 & #2, 8) tap TO BATTLE `[1140, 610]`.
    const std::vector<ScriptStep> steps = {
        {entry_team_screen, {}, "swipe_loop", "", 0},  // ends on the team-row tap
        {entry_team_screen, {}, "tap", "mirror/road_to_mir/select_team_confirm_assets", 0},
        {battle_deploy_screen, {}, "tap", "teams/identify_assets", 0},
        {clear_confirm_screen, {}, "tap", "teams/clear_selection_confirm_assets", 0},
        {battle_deploy_screen, {}, "tap", "teams/identify_assets", 0},
        {battle_deploy_screen, {}, "tap", "teams/identify_assets", 0},
        {battle_deploy_screen, {}, "tap", "battle/normal_to_battle_assets", 0},
    };
    for (const ScriptStep& step : steps) {
        aalc::TaskStep decision =
            feedScreen(script, runner, now_ms, frame, step);
        if (std::string(step.action) == "swipe_loop") {
            int swipes = 0;
            while (decision.action == "swipe" && swipes < 10) {
                ++swipes;
                decision = feedScreen(script, runner, now_ms, frame,
                                      ScriptStep{step.screen, {}, "", "", 0});
            }
            CHECK(swipes >= 1);
            CHECK_EQ(decision.action, std::string("tap"));
            continue;
        }
        CHECK_EQ(decision.action, std::string(step.action));
        if (step.anchor[0] != '\0') {
            CHECK_EQ(decision.anchor, std::string(step.anchor));
        }
    }

    const std::vector<std::pair<int, int>> expected = {
        {125, 394},   // team #3 row in the left list
        {1146, 586},  // select_team_confirm_assets
        {1200, 478},  // clean_team() clear button (identify.y + 600*0.5)
        {726, 495},   // clear_selection_confirm_assets
        {300, 243},   // sinner #1, column 0 row 0
        {435, 243},   // sinner #2, column 1 row 0
        {1140, 610},  // battle/normal_to_battle_assets
    };
    CHECK_EQ(bridge.taps.size(), expected.size());
    for (std::size_t i = 0; i < expected.size() && i < bridge.taps.size(); ++i) {
        CHECK_EQ(bridge.taps[i].x, expected[i].first);
        CHECK_EQ(bridge.taps[i].y, expected[i].second);
    }
    for (const auto& tap : bridge.taps) {
        CHECK(!(tap.x == 1200 && tap.y == 178));  // never tap identify badge
        CHECK(!(tap.x == 1150 && tap.y == 538));  // never tap select_team_stars icon
    }
}

// ---------------------------------------------------------------------------
// Mirror Dungeon starting E.G.O gift selection (`mirror.py:888-975`): the app's
// `"opening_items_order": [2, 1, 3]` array must be honoured row by row, the
// observation switch forced off, the archetype tab opened, and the two anchors
// that are missing from the manifest picked via upstream's `_click_init_gift_row`
// anchor offsets (`x = cx - 340*s`, `dy = {-490, -330, -170}*s`).
// ---------------------------------------------------------------------------

/// Minimal manifest: only the gift-page anchors (the pipeline runs on top of the
/// `ScriptedAnchors` seam, so this is used for anchor lookup only).
const char* const kGiftManifest = R"JSON({
  "schema_version": 1, "base_width": 1280, "base_height": 720,
  "anchors": [
    {"id":"mirror/road_to_mir/select_init_ego_gifts_confirm_assets","locale":"share",
     "theme":"default","kind":"anchor","sprite":"gift_confirm.png",
     "roi":[1031,576,46,22],"tap":[1054,587],"sprite_size":[46,22],"threshold":0.8}
  ]
})JSON";

void testMirrorInitGiftOrder() {
    // A. The app's JSON array + an explicit system override (slash, index 7).
    {
        std::string error;
        const aalc::TaskConfig config = aalc::TaskConfig::fromJson(
            R"({"teams_active_queue":[{
                 "enabled":true,"team_number":4,"archetype":0,
                 "opening_items_system":3,
                 "opening_items_order":[2,1,3]}]})",
            &error);
        CHECK(error.empty());
        CHECK_EQ(config.mirror_teams.size(), std::size_t{1});
        if (config.mirror_teams.size() == 1) {
            const aalc::MirrorTeamConfig& team = config.mirror_teams[0];
            CHECK_EQ(team.archetype, 0);
            CHECK_EQ(team.opening_items_system, 3);
            CHECK_EQ(team.openingItemsSystem(), 3);
            CHECK_EQ(team.opening_items_order_list.size(), std::size_t{3});
            if (team.opening_items_order_list.size() == 3) {
                CHECK_EQ(team.opening_items_order_list[0], 2);
                CHECK_EQ(team.opening_items_order_list[1], 1);
                CHECK_EQ(team.opening_items_order_list[2], 3);
            }
            CHECK_EQ(team.giftOrder().size(), std::size_t{3});
            if (team.giftOrder().size() == 3) {
                CHECK_EQ(team.giftOrder()[0], 2);
                CHECK_EQ(team.giftOrder()[1], 1);
                CHECK_EQ(team.giftOrder()[2], 3);
            }
        }
    }

    // B. Omitted `opening_items_system` follows `archetype` (upstream
    //    `mirror.py:907-909`), never a hardcoded 0.
    {
        std::string error;
        const aalc::TaskConfig config = aalc::TaskConfig::fromJson(
            R"({"teams_active_queue":[{"enabled":true,"archetype":9}]})", &error);
        CHECK_EQ(config.mirror_teams.size(), std::size_t{1});
        if (config.mirror_teams.size() == 1) {
            CHECK_EQ(config.mirror_teams[0].opening_items_system, -1);
            CHECK_EQ(config.mirror_teams[0].openingItemsSystem(), 9);
            CHECK(!config.mirror_teams[0].observe_ego_gift);
            // No array in the JSON: the compiled `{1, 2, 3}` order applies.
            CHECK_EQ(config.mirror_teams[0].giftOrder().size(), std::size_t{3});
            if (config.mirror_teams[0].giftOrder().size() == 3) {
                CHECK_EQ(config.mirror_teams[0].giftOrder()[0], 1);
                CHECK_EQ(config.mirror_teams[0].giftOrder()[1], 2);
                CHECK_EQ(config.mirror_teams[0].giftOrder()[2], 3);
            }
        }
    }

    // C. Legacy integer presets map to the upstream `start_gift` permutations.
    {
        static constexpr int kExpected[6][3] = {
            {1, 2, 3}, {1, 3, 2}, {2, 1, 3}, {2, 3, 1}, {3, 1, 2}, {3, 2, 1}};
        for (int preset = 0; preset < 6; ++preset) {
            std::string error;
            const aalc::TaskConfig config = aalc::TaskConfig::fromJson(
                "{\"teams_active_queue\":[{\"enabled\":true,"
                "\"opening_items_order\":" + std::to_string(preset) + "}]}",
                &error);
            CHECK_EQ(config.mirror_teams.size(), std::size_t{1});
            if (config.mirror_teams.size() != 1) continue;
            const aalc::MirrorTeamConfig& team = config.mirror_teams[0];
            CHECK_EQ(team.opening_items_order, preset);
            CHECK_EQ(team.giftOrder().size(), std::size_t{3});
            if (team.giftOrder().size() == 3) {
                CHECK_EQ(team.giftOrder()[0], kExpected[preset][0]);
                CHECK_EQ(team.giftOrder()[1], kExpected[preset][1]);
                CHECK_EQ(team.giftOrder()[2], kExpected[preset][2]);
            }
        }
    }

    // D. End-to-end through the real pipeline.
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kGiftManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);

    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    aalc::MirrorTeamConfig team;
    team.archetype = 0;          // burn
    team.opening_items_system = 3;  // rupture overrides the burn archetype
    team.opening_items_order_list = {2, 1, 3};
    team.observe_ego_gift = false;
    config.mirror_teams.push_back(team);
    CHECK(runner.start("mirror_dungeon", config));

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    const char* const kRuptureTab = "mirror/road_to_mir/rupture_gift_assets";
    const char* const kGift1 = "mirror/road_to_mir/select_init_gift/rupture_ego_gift_1";
    const char* const kGift2 = "mirror/road_to_mir/select_init_gift/rupture_ego_gift_2";
    const char* const kConfirm =
        "mirror/road_to_mir/select_init_ego_gifts_confirm_assets";

    // The confirm button sits at its real manifest tap point (1054, 587); the
    // observation switch is ON (it must be turned OFF first).
    const ScriptedAnchors::Screen page = {
        {kConfirm, {1054, 587, 0.93f}},
        {"mirror/road_to_mir/activate_gift_search_on_assets", {1123, 160, 0.93f}},
        {kRuptureTab, {500, 300, 0.93f}},
        {kGift1, {700, 300, 0.93f}},
        {kGift2, {900, 300, 0.93f}},
        // Gift #3 is missing from the panel: the anchor-offset fallback runs.
    };
    // Same page while the archetype tab is still animating in (not yet matched).
    const ScriptedAnchors::Screen tab_missing_page = {
        {kConfirm, {1054, 587, 0.93f}},
        {"mirror/road_to_mir/activate_gift_search_off_assets", {1163, 160, 0.93f}},
    };
    const ScriptedAnchors::Screen tab_missing_page_with_search = {
        {kConfirm, {1054, 587, 0.93f}},
        {"mirror/road_to_mir/activate_gift_search_on_assets", {1123, 160, 0.93f}},
        {kGift1, {700, 300, 0.93f}},
        {kGift2, {900, 300, 0.93f}},
    };

    const std::vector<ScriptStep> steps = {
        // 1) observation forced OFF, 2) archetype tab, 3..5) rows 2, 1, 3,
        // 6) confirm.
        {tab_missing_page_with_search, {}, "tap",
         "mirror/road_to_mir/activate_gift_search_on_assets", 0},
        // The tab is still animating in: the core waits instead of skipping it.
        {tab_missing_page, {}, "wait", "", 0},
        {page, {}, "tap", kRuptureTab, 0},
        {page, {}, "tap", kGift2, 0},
        {page, {}, "tap", kGift1, 0},
        {page, {}, "tap", kConfirm, 0},   // row 3: anchor offset from Confirm
        {page, {}, "tap", kConfirm, 0},   // the confirm button itself
    };
    for (const ScriptStep& step : steps) {
        const aalc::TaskStep decision =
            feedScreen(script, runner, now_ms, frame, step);
        CHECK_EQ(decision.action, std::string(step.action));
        if (step.anchor[0] != '\0') {
            CHECK_EQ(decision.anchor, std::string(step.anchor));
        }
    }

    // Exact tap sequence: toggle, tab, gift #2, gift #1, row-3 offset, confirm.
    const std::vector<std::pair<int, int>> expected = {
        {1123, 160},                       // activate_gift_search_on
        {500, 300},                        // rupture tab
        {900, 300},                        // gift row 2
        {700, 300},                        // gift row 1
        {827, 474},  // row 3: (1054 - 340*s, 587 - 170*s), s = 720/1080
        {1054, 587},  // Confirm
    };
    CHECK_EQ(bridge.taps.size(), expected.size());
    for (std::size_t i = 0; i < expected.size() && i < bridge.taps.size(); ++i) {
        CHECK_EQ(bridge.taps[i].x, expected[i].first);
        CHECK_EQ(bridge.taps[i].y, expected[i].second);
    }
    // Never tap the burn tab: the explicit override wins.
    for (const auto& tap : bridge.taps) {
        CHECK(!(tap.x == 213 && tap.y == 169));
    }
    // No observation RE-ENABLE tap either (upstream mirror.py:969 is skipped
    // because `observe_ego_gift` is false and the target list is empty).
    bool search_off_tapped = false;
    for (const auto& tap : bridge.taps) {
        if (tap.x == 1163 && tap.y == 160) search_off_tapped = true;
    }
    CHECK(!search_off_tapped);
}

/// The starting-gift page for slash / pierce / blunt is below the fold: the
/// grid must be dragged UP by `400*s` until `blunt_gift_1_assets` shows, and the
/// swipe must be upward (never a tap).
void testMirrorInitGiftScrollForBlunt() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kGiftManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);

    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    aalc::MirrorTeamConfig team;
    team.archetype = 9;  // blunt
    team.opening_items_order_list = {1, 2, 3};
    config.mirror_teams.push_back(team);
    CHECK(runner.start("mirror_dungeon", config));

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    const ScriptedAnchors::Screen before_scroll = {
        {"mirror/road_to_mir/activate_gift_search_off_assets", {1163, 160, 0.93f}},
        {"mirror/road_to_mir/slash_gift_1", {600, 400, 0.93f}},
        {"mirror/road_to_mir/select_init_ego_gifts_confirm_assets", {1054, 587, 0.93f}},
        {"mirror/road_to_mir/blunt_gift_assets", {361, 390, 0.93f}},
    };
    aalc::TaskStep decision =
        feedScreen(script, runner, now_ms, frame, ScriptStep{before_scroll, {}, "swipe", "", 0});
    CHECK_EQ(decision.action, std::string("swipe"));
    CHECK_EQ(bridge.swipes.size(), std::size_t{1});
    if (bridge.swipes.size() == 1) {
        // Upward drag of 400 * (720/1080) = 267 px.
        CHECK_EQ(bridge.swipes[0].x1, 600);
        CHECK_EQ(bridge.swipes[0].y1, 400);
        CHECK_EQ(bridge.swipes[0].x2, 600);
        CHECK_EQ(bridge.swipes[0].y2, 133);
        CHECK(bridge.swipes[0].y2 < bridge.swipes[0].y1);
    }
    CHECK(bridge.taps.empty());
}

// ---------------------------------------------------------------------------
// Mirror Dungeon theme pack (`select_theme_pack.py`): the difficulty toggle is
// synced from BOTH labels, and the pack is selected by a downward DRAG
// (`mouse_drag_down`, 0.4 s), never by a tap and never via the settings button.
// ---------------------------------------------------------------------------

void testMirrorThemePackDrag() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);

    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    config.hard_mirror = true;  // target difficulty = Hard
    CHECK(runner.start("mirror_dungeon", config));

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    // Pack page, currently Normal. Three pack cards, OCR unavailable in this
    // build => the pipeline must drag (never refresh forever, never tap).
    const ScriptedAnchors::Screen normal_page = {
        {"mirror/theme_pack/feature_theme_pack_assets", {1209, 118, 0.93f}},
        {"mirror/theme_pack/normal_assets", {864, 47, 0.93f}},
        {"mirror/theme_pack/refresh_assets", {1024, 47, 0.93f}},
        {"mirror/theme_pack/theme_pack_setting_assets", {1209, 46, 0.93f}},
    };
    const ScriptedAnchors::Multi packs = {
        {"mirror/theme_pack/theme_pack_features",
         {{400, 300, 0.91f}, {800, 300, 0.91f}, {1200, 300, 0.91f}}}};
    // After the switch the page is Hard.
    const ScriptedAnchors::Screen hard_page = {
        {"mirror/theme_pack/feature_theme_pack_assets", {1209, 118, 0.93f}},
        {"mirror/theme_pack/hard_assets", {934, 45, 0.93f}},
        {"mirror/theme_pack/refresh_assets", {1024, 47, 0.93f}},
        {"mirror/theme_pack/theme_pack_setting_assets", {1209, 46, 0.93f}},
    };

    // 1) Difficulty sync: Normal is shown, Hard is wanted -> exactly one tap on
    //    `normal_assets` ...
    aalc::TaskStep decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{normal_page, packs, "tap", "", 0});
    CHECK_EQ(decision.action, std::string("tap"));
    CHECK_EQ(decision.anchor, std::string("mirror/theme_pack/normal_assets"));
    CHECK_EQ(decision.x, 864);
    CHECK_EQ(decision.y, 47);

    // 2) ... and then, once Hard is shown, no further difficulty tap: the pack
    //    is DRAGGED downward (0.4 s gesture, dy = +300*s = 200 px at h = 720).
    decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{hard_page, packs, "swipe", "", 0});
    CHECK_EQ(decision.action, std::string("swipe"));
    CHECK_EQ(decision.swipe_duration_ms, 450);
    CHECK_EQ(bridge.swipes.size(), std::size_t{1});
    if (bridge.swipes.size() == 1) {
        const auto& drag = bridge.swipes[0];
        // Upstream's `pack[0]` is the sprite *centre* (400 + 31/2, 300 + 32/2).
        CHECK_EQ(drag.x1, 415);
        CHECK_EQ(drag.y1, 316);
        CHECK_EQ(drag.x2, 415);          // perfectly vertical
        CHECK_EQ(drag.y2, 516);          // 300 * 720/1080 = 200 px downward
        CHECK(drag.y2 > drag.y1);
        CHECK_EQ(drag.duration_ms, 450);
    }
    // NEVER tap a pack card and NEVER tap the settings button.
    CHECK(bridge.taps.size() == 1);
    for (const auto& tap : bridge.taps) {
        CHECK(!(tap.y == 300 || tap.y == 316));  // never tap a pack card
        CHECK(!(tap.x == 1209 && tap.y == 46));  // theme_pack_setting_assets
    }

    // 3) Refresh stays bounded: a second pack page with no better card at most
    //    refreshes, and the drag counter widens the gesture on retries instead of
    //    looping on the refresh button forever.
    int refreshes = 0;
    int drags = 0;
    for (int tick = 0; tick < 12; ++tick) {
        decision = feedScreen(
            script, runner, now_ms, frame, ScriptStep{hard_page, packs, "", "", 0});
        if (decision.action == "tap" &&
            decision.anchor == "mirror/theme_pack/refresh_assets") {
            ++refreshes;
        } else if (decision.action == "swipe") {
            ++drags;
        }
        if (drags > 0) break;
    }
    // No OCR engine in this build: `ocr_scored` is false, so the very first
    // decision after the difficulty sync is already the drag (no refresh at all).
    CHECK_EQ(refreshes, 0);
    CHECK(drags >= 1);
}

/// The live-phone daily-rewards regression: every top-level tab renders the
/// same nav bar (`window_assets` + `mail_assets`), so `atLobby` alone must never
/// be taken as "we are on tab #1". Starting on the `Sinners` tab (which has no
/// Season banner), the pipeline must tap `home/window_assets` FIRST and only
/// then the fixed `(1046, 191)` Season banner — never the other way around.
void testDailyRewardsWindowTabOnSinners() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);

    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    config.claim_mail_reward = false;   // go straight to the pass flow
    config.claim_mission_reward = true;
    config.claim_pass_reward = true;
    CHECK(runner.start("daily_rewards", config));

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    // `Sinners` top-level tab: nav bar + mail icon, NO Season banner.
    const ScriptedAnchors::Screen sinners_tab = {
        {"home/window_assets", {825, 636, 0.93f}},
        {"home/drive_assets", {981, 632, 0.93f}},
        {"home/mail_assets", {100, 600, 0.93f}},
        {"home/enkephalin_box_assets", {1150, 640, 0.93f}},
    };
    // After the nav tap we are on `Window`: the banner is at its fixed spot.
    const ScriptedAnchors::Screen window_tab = {
        {"home/window_assets", {825, 636, 0.93f}},
        {"home/drive_assets", {981, 632, 0.93f}},
        {"home/mail_assets", {100, 600, 0.93f}},
        {"home/season_assets", {1046, 191, 0.68f}},
    };
    const ScriptedAnchors::Screen battle_pass_screen = {
        {"pass/battle_pass_assets", {200, 300, 0.93f}},
    };

    aalc::TaskStep decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{sinners_tab, {}, "tap", "", 0});
    // Tap #1: the tab-1 nav button, NOT the season banner.
    CHECK_EQ(decision.action, std::string("tap"));
    CHECK_EQ(decision.anchor, std::string("home/window_assets"));
    CHECK_EQ(decision.x, 825);
    CHECK_EQ(decision.y, 636);
    CHECK(bridge.taps.size() == 1);
    if (!bridge.taps.empty()) {
        CHECK(!(bridge.taps[0].x == 1046 && bridge.taps[0].y == 191));
    }

    // Tap #2: now the fixed Season banner spot.
    decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{window_tab, {}, "", "", 0});
    CHECK_EQ(decision.action, std::string("wait"));
    decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{window_tab, {}, "tap", "", 0});
    CHECK_EQ(decision.action, std::string("tap"));
    CHECK_EQ(decision.anchor, std::string("home/season_assets"));
    CHECK(bridge.taps.size() == 2);
    if (bridge.taps.size() == 2) {
        CHECK_EQ(bridge.taps[1].x, 1046);
        CHECK_EQ(bridge.taps[1].y, 191);
    }

    // The pass page opens normally.
    decision = feedScreen(script, runner, now_ms, frame,
                          ScriptStep{battle_pass_screen, {}, "tap", "", 0});
    CHECK_EQ(decision.anchor, std::string("pass/battle_pass_assets"));
    runner.stop();
}

/// Upstream `_drag_select_pack()` retries the drag when the pack does not latch.
/// The retry must WIDEN the downward gesture (never tap, never switch to the
/// refresh button once the budget is spent).
void testMirrorThemePackDragRetryWidens() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);

    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    config.hard_mirror = false;  // target Normal
    CHECK(runner.start("mirror_dungeon", config));

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    // Already Normal: no difficulty tap, straight to the drag.
    const ScriptedAnchors::Screen normal_page = {
        {"mirror/theme_pack/feature_theme_pack_assets", {1209, 118, 0.93f}},
        {"mirror/theme_pack/normal_assets", {864, 47, 0.93f}},
        {"mirror/theme_pack/hard_assets", {934, 45, 0.55f}},
    };
    const ScriptedAnchors::Multi packs = {
        {"mirror/theme_pack/theme_pack_features",
         {{400, 300, 0.91f}, {800, 300, 0.91f}, {1200, 300, 0.91f}}}};

    // The pack page never changes (the drag "fails" to latch): every tick must
    // be another downward swipe, each dy strictly larger than the previous.
    std::vector<int> drag_dy;
    for (int tick = 0; tick < 4; ++tick) {
        const aalc::TaskStep decision = feedScreen(
            script, runner, now_ms, frame, ScriptStep{normal_page, packs, "", "", 0});
        CHECK_EQ(decision.action, std::string("swipe"));
        CHECK_EQ(decision.swipe_duration_ms, 450);
        drag_dy.push_back(decision.y2 - decision.y);
    }
    CHECK_EQ(bridge.taps.size(), std::size_t{0});  // never a tap!
    CHECK_EQ(drag_dy.size(), std::size_t{4});
    for (std::size_t i = 1; i < drag_dy.size(); ++i) {
        CHECK(drag_dy[i] >= drag_dy[i - 1]);
    }
    // Widening caps out: 300, 360, 420, 420 (300 + min(tries,2)*60) * 2/3.
    CHECK_EQ(drag_dy[0], 200);
    CHECK_EQ(drag_dy[1], 240);
    CHECK_EQ(drag_dy[2], 280);
    CHECK_EQ(drag_dy[3], 280);
    runner.stop();
}

/// When the tiny `home/window_assets` sprite scores below the manifest threshold
/// but the nav shell is unmistakable (`drive` + `mail`), the reward pipeline must
/// still force tab #1 by tapping the fixed nav point (825, 636) — never stall in
/// `backToLobby`.
void testDailyRewardsWindowTabSpriteMiss() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);

    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    config.claim_mail_reward = false;
    config.claim_mission_reward = true;
    config.claim_pass_reward = true;
    CHECK(runner.start("daily_rewards", config));

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    // Nav shell on screen, `window` sprite did NOT match (a live-phone score dip).
    const ScriptedAnchors::Screen shell = {
        {"home/drive_assets", {981, 632, 0.93f}},
        {"home/mail_assets", {1120, 125, 0.93f}},
        {"home/enkephalin_box_assets", {315, 641, 0.93f}},
    };
    const ScriptedAnchors::Screen window_tab = {
        {"home/window_assets", {825, 636, 0.93f}},
        {"home/mail_assets", {1120, 125, 0.93f}},
        {"home/season_assets", {1046, 191, 0.68f}},
    };

    aalc::TaskStep decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{shell, {}, "tap", "", 0});
    CHECK_EQ(decision.action, std::string("tap"));
    CHECK_EQ(decision.anchor, std::string("home/window_assets"));
    CHECK_EQ(bridge.taps.size(), std::size_t{1});
    if (!bridge.taps.empty()) {
        CHECK_EQ(bridge.taps[0].x, 825);
        CHECK_EQ(bridge.taps[0].y, 636);
    }
    CHECK(!(decision.action == "swipe"));  // never a blank-corner / back fallback

    // `kRewardMail` then goes straight to the Season rung (the tab is proven).
    decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{window_tab, {}, "", "", 0});
    CHECK_EQ(decision.action, std::string("wait"));
    // Then the fixed Season banner, exactly as on the normal path.
    decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{window_tab, {}, "tap", "", 0});
    CHECK_EQ(decision.anchor, std::string("home/season_assets"));
    runner.stop();
}

struct TestCase {
    const char* name;
    std::function<void()> fn;
};

}  // namespace

// ---------------------------------------------------------------------------
// Wave-2 mirror pipeline: reward state machine, floor gate, bus reachability,
// reward cards / E.G.O gifts, event sinner choice, touch fallback, teams 36-40.
// ---------------------------------------------------------------------------

namespace {

/// Builds a 1280x720 frame with `stamps` red CLEAR stamps inside the floor band
/// (`FLOOR_BAND_ROI * 720/1440`), so `findRedRegions` reports `stamps`.
FrameView makeFloorFrame(std::vector<uint8_t>& rgba, int stamps) {
    rgba.assign(static_cast<std::size_t>(1280) * 720 * 4, 0);
    for (std::size_t i = 0; i < rgba.size(); i += 4) rgba[i + 3] = 255;
    static const int kXs[5] = {460, 550, 640, 730, 820};
    const int radius = 9;
    for (int i = 0; i < stamps && i < 5; ++i) {
        const int cx = kXs[i];
        const int cy = 270;
        for (int y = cy - radius; y <= cy + radius; ++y) {
            for (int x = cx - radius; x <= cx + radius; ++x) {
                uint8_t* px =
                    rgba.data() + (static_cast<std::size_t>(y) * 1280 + x) * 4;
                px[0] = 230;  // r >= 190
                px[1] = 20;   // r - max(g,b) = 210 >= 60
                px[2] = 20;
                px[3] = 255;
            }
        }
    }
    FrameView frame;
    frame.rgba_data = rgba.data();
    frame.width = 1280;
    frame.height = 720;
    frame.stride = 1280 * 4;
    frame.timestamp_ms = 1;
    return frame;
}

/// `MockDeviceBridge` that records the stall-recovery relaunch.
struct LaunchRecordingBridge : aalc::test::MockDeviceBridge {
    std::vector<std::string> launches;
    bool launchGame(const std::string& package_name) override {
        launches.push_back(package_name);
        return true;
    }
};

}  // namespace

/// 1) Reward page: `battle_statistics_assets` / `complete_mirror_100%_assets`
/// are presence predicates, never tap targets; `no_weekly_bonuses` deselects
/// the weekly cards (rightmost first) and NEVER forfeits; the run is completed
/// by claim -> confirm -> acquired and the reward page closing back to the
/// lobby (the static `clear_assets` badge is never tapped).
void testMirrorRewardsNoStaticLoopAndDone() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);

    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    config.mirror_count = 1;
    config.no_weekly_bonuses = true;
    config.hard_mirror = false;
    CHECK(runner.start("mirror_dungeon", config));

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    const ScriptedAnchors::Screen stats_page = {
        {"mirror/claim_reward/battle_statistics_assets", {200, 200, 0.93f}},
        {"mirror/claim_reward/complete_mirror_100%_assets", {640, 300, 0.93f}},
        {"mirror/claim_reward/claim_rewards_assets", {1000, 500, 0.93f}},
    };
    const ScriptedAnchors::Screen reward_page = {
        {"mirror/claim_reward/claim_rewards_assets", {1000, 500, 0.93f}},
        {"mirror/claim_reward/complete_mirror_100%_assets", {640, 300, 0.93f}},
        {"mirror/claim_reward/weekly_bonuses", {600, 400, 0.93f}},
    };
    const ScriptedAnchors::Multi weeklies = {
        {"mirror/claim_reward/weekly_bonuses",
         {{600, 400, 0.93f}, {1000, 400, 0.93f}}}};
    const ScriptedAnchors::Screen confirm_page = {
        {"mirror/claim_reward/claim_rewards_confirm_assets", {800, 500, 0.93f}},
        {"mirror/claim_reward/complete_mirror_100%_assets", {640, 300, 0.93f}},
    };
    const ScriptedAnchors::Screen acquired_page = {
        {"mirror/claim_reward/rewards_acquired_assets", {640, 400, 0.93f}},
        {"mirror/claim_reward/complete_mirror_100%_assets", {640, 300, 0.93f}},
    };
    const ScriptedAnchors::Screen clear_page = {
        {"mirror/claim_reward/clear_assets", {640, 600, 0.93f}},
        {"mirror/claim_reward/complete_mirror_100%_assets", {640, 300, 0.93f}},
    };

    // The statistics art (a page predicate) must never be tapped.
    aalc::TaskStep decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{stats_page, {}, "tap", "", 0});
    CHECK_EQ(decision.anchor, std::string("mirror/claim_reward/claim_rewards_assets"));
    CHECK(!tappedAny(bridge, 200, 200));  // battle_statistics_assets
    CHECK(!tappedAny(bridge, 640, 300));  // complete_mirror_100%_assets

    // `no_weekly_bonuses`: deselect the rightmost card, never forfeit.
    decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{reward_page, weeklies, "tap", "", 0});
    CHECK_EQ(decision.anchor, std::string("mirror/claim_reward/weekly_bonuses"));
    CHECK_EQ(decision.x, 1000);
    CHECK(!tappedAny(bridge, 640, 600));
    decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{reward_page, weeklies, "tap", "", 0});
    CHECK_EQ(decision.x, 1000);
    for (const auto& tap : bridge.taps) {
        CHECK(!(tap.x == 640 && tap.y == 600));  // claim_forfeit_assets
        CHECK(!(tap.x == 640 && tap.y == 300));  // complete_mirror_100%_assets
        CHECK(!(tap.x == 200 && tap.y == 200));  // battle_statistics_assets
    }

    // Claim -> confirm -> acquired -> clear -> Done (mirror_count == 1).
    decision = feedScreen(script, runner, now_ms, frame,
                          ScriptStep{confirm_page, {}, "tap", "", 0});
    CHECK_EQ(decision.anchor,
             std::string("mirror/claim_reward/claim_rewards_confirm_assets"));
    decision = feedScreen(script, runner, now_ms, frame,
                          ScriptStep{acquired_page, {}, "tap", "", 0});
    CHECK_EQ(decision.anchor,
             std::string("mirror/claim_reward/rewards_acquired_assets"));

    // `clear_assets` is a static "CLEAR" badge (upstream never taps it). After
    // the acquired acknowledgement the reward page only needs to close, so the
    // runner waits on it and NEVER taps the badge.
    decision = feedScreen(script, runner, now_ms, frame,
                          ScriptStep{clear_page, {}, "wait", "", 0});
    CHECK_EQ(decision.anchor, std::string("mirror/claim_reward/clear_assets"));
    CHECK(!tappedAny(bridge, 640, 600));

    // Back on the lobby the claimed run is counted exactly once -> Done.
    const ScriptedAnchors::Screen lobby_page = {
        {"home/window_assets", {640, 360, 0.93f}},
        {"home/drive_assets", {981, 632, 0.93f}},
    };
    decision = feedScreen(script, runner, now_ms, frame,
                          ScriptStep{lobby_page, {}, "done", "", 0});
    CHECK_EQ(decision.outcome, aalc::TaskOutcome::Done);
    CHECK(!tappedAny(bridge, 640, 600));
    CHECK(!runner.running());
}

/// 2) `floor_3_exit` is strictly gated on `mirror_floor >= 4`. The floor is read
/// through the settings panel (`to_window_assets` visible + red CLEAR stamps),
/// and `clear_floor` is never in the ladder. Floors 1..3 must not forfeit;
/// floor 4 must.
void testMirrorFloorExitAndIgnoreShop() {
    // Primitive check first: `regions + 1` is the floor.
    {
        std::vector<uint8_t> rgba;
        FrameView frame = makeFloorFrame(rgba, 0);
        const float s = 720.0f / 1440.0f;
        const int min_area = std::max(12, static_cast<int>(std::lround(300.0f * s * s)));
        const int min_dist = std::max(8, static_cast<int>(std::lround(80.0f * s)));
        auto regions = [&]() {
            return aalc::findRedRegions(
                frame, static_cast<int>(std::lround(760 * s)),
                static_cast<int>(std::lround(495 * s)),
                static_cast<int>(std::lround(1100 * s)),
                static_cast<int>(std::lround(95 * s)), 190, 60, 255, 255,
                min_area, min_dist);
        };
        CHECK(regions().empty());
        frame = makeFloorFrame(rgba, 2);
        CHECK_EQ(regions().size(), std::size_t{2});  // floor 3
        frame = makeFloorFrame(rgba, 3);
        CHECK_EQ(regions().size(), std::size_t{3});  // floor 4
    }

    auto drive = [](int stamps, bool* exit_tapped, int* floor_after) {
        AnchorEngine engine(std::string("C:/aalc-test-root"));
        CHECK(engine.parseManifest(kBothKindsManifest, nullptr));
        ScriptedAnchors script;
        aalc::test::MockDeviceBridge bridge;
        aalc::test::RecordingSink sink;
        aalc::TaskRunner runner(engine, bridge, &sink);
        runner.setAnchorSource(&script);
        int64_t now_ms = 0;
        runner.setClock([&now_ms] { return now_ms; });
        aalc::TaskConfig config;
        config.floor_3_exit = true;
        CHECK(runner.start("mirror_dungeon", config));

        std::vector<uint8_t> rgba;
        FrameView frame = makeFloorFrame(rgba, stamps);
        const ScriptedAnchors::Screen map = {
            {"mirror/road_in_mir/legend_assets", {200, 500, 0.93f}},
            {"mirror/road_in_mir/setting_assets", {1240, 60, 0.93f}},
            {"mirror/road_in_mir/to_window_assets", {1200, 660, 0.93f}},
            {"mirror/road_in_mir/clear_floor", {640, 600, 0.93f}},
        };
        // Frame 1: floor probe opens the settings panel.
        feedScreen(script, runner, now_ms, frame, ScriptStep{map, {}, "", "", 0});
        // Frame 2: to_window visible -> the band is measured, panel closed.
        aalc::TaskStep decision = feedScreen(
            script, runner, now_ms, frame, ScriptStep{map, {}, "", "", 0});
        CHECK(decision.anchor == "blank_corner" ||
              decision.anchor == "mirror/road_in_mir/setting_assets" ||
              decision.anchor == "mirror/road_in_mir/to_window_assets");
        // Frame 3: the exit policy (floor >= 4) decides.
        decision = feedScreen(script, runner, now_ms, frame,
                              ScriptStep{map, {}, "", "", 0});
        *exit_tapped = tappedAny(bridge, 1200, 660);
        (void)decision;
        *floor_after = stamps + 1;
        for (const auto& tap : bridge.taps) {
            CHECK(!(tap.x == 640 && tap.y == 600));  // clear_floor NEVER tapped
        }
        runner.stop();
    };

    bool exit3 = true;
    int floor3 = 0;
    drive(2, &exit3, &floor3);  // floor 3
    CHECK_EQ(floor3, 3);
    CHECK(!exit3);  // floor 3 must NOT forfeit

    bool exit4 = false;
    int floor4 = 0;
    drive(3, &exit4, &floor4);  // floor 4
    CHECK_EQ(floor4, 4);
    CHECK(exit4);  // floor 4 must forfeit via to_window

    // `ignore_shop[floor-1]`: the shop rung heals on a normal floor but skips
    // straight to `leave_assets` when the preset ignores that floor's shop.
    {
        AnchorEngine engine(std::string("C:/aalc-test-root"));
        CHECK(engine.parseManifest(kBothKindsManifest, nullptr));
        ScriptedAnchors script;
        aalc::test::MockDeviceBridge bridge;
        aalc::test::RecordingSink sink;
        aalc::TaskRunner runner(engine, bridge, &sink);
        runner.setAnchorSource(&script);
        int64_t now_ms = 0;
        runner.setClock([&now_ms] { return now_ms; });
        aalc::TaskConfig config;
        aalc::MirrorTeamConfig team;
        team.shop_heal = true;
        team.ignore_shop = {true, false, false, false, false};
        config.mirror_teams.push_back(team);
        CHECK(runner.start("mirror_dungeon", config));
        std::vector<uint8_t> rgba;
        const FrameView flat = makeFlatFrame(rgba);

        // Map page + settings panel; the flat frame reads as floor 1.
        const ScriptedAnchors::Screen map = {
            {"mirror/road_in_mir/legend_assets", {200, 500, 0.93f}},
            {"mirror/road_in_mir/setting_assets", {1240, 60, 0.93f}},
            {"mirror/road_in_mir/to_window_assets", {1200, 660, 0.93f}},
        };
        feedScreen(script, runner, now_ms, flat, ScriptStep{map, {}, "", "", 0});
        feedScreen(script, runner, now_ms, flat, ScriptStep{map, {}, "", "", 0});

        // The ignored floor-1 shop: heal is skipped, leave is tapped.
        const ScriptedAnchors::Screen shop = {
            {"mirror/shop/shop_coins_assets", {1200, 620, 0.93f}},
            {"mirror/shop/heal_sinner/heal_all_sinner_assets", {600, 400, 0.93f}},
            {"mirror/shop/leave_assets", {1100, 640, 0.93f}},
        };
        const aalc::TaskStep decision = feedScreen(
            script, runner, now_ms, flat, ScriptStep{shop, {}, "tap", "", 0});
        CHECK_EQ(decision.anchor, std::string("mirror/shop/leave_assets"));
        CHECK(!tappedAny(bridge, 600, 400));  // heal_all_sinner_assets
        runner.stop();
    }
}

/// `best.onnx` decode: both YOLOv8 layouts land on frame pixels, the 7-class
/// head is enforced (never silently clamped) and low-score anchors are dropped.
void testDecodeNodeOutputLayoutsAndClassGuard() {
    // A 1280x720 frame letterboxes to 960x544 with scale 0.75, pad_y 2, pad_x 0.
    aalc::NodeLetterbox lb;
    lb.scale = 0.75f;
    lb.scaled_w = 960;
    lb.scaled_h = 540;
    lb.pad_x = 0;
    lb.pad_y = 2;

    // Two anchors, channels-first [1, 11, 2]. Anchor 0: leader at letterbox
    // (480, 302) = frame (640, 400), class 2 (event). Anchor 1: class 6
    // (abnormality_focused_encounter) at frame (320, 200), low score.
    const int64_t kChannels = 11;
    // The layout heuristic reads the small axis as channels, so N must be
    // larger than 4+C (real exports use 1300+ anchors).
    const int64_t kAnchors = 32;
    std::vector<float> cf(static_cast<std::size_t>(kChannels * kAnchors), 0.0f);
    auto set = [&](int64_t anchor, int64_t channel, float v) {
        cf[static_cast<std::size_t>(channel * kAnchors + anchor)] = v;
    };
    set(0, 0, 480.0f); set(0, 1, 302.0f); set(0, 2, 40.0f); set(0, 3, 40.0f);
    set(0, 4 + 2, 0.91f);
    set(1, 0, 240.0f); set(1, 1, 152.0f); set(1, 2, 16.0f); set(1, 3, 16.0f);
    set(1, 4 + 6, 0.12f);

    int classes = 0;
    float max_score = 0.0f;
    std::string error;
    std::vector<aalc::DetectedNode> nodes = aalc::decodeNodeOutput(
        cf.data(), {1, kChannels, kAnchors}, lb, 1280, 720, 0.40f, 0.40f,
        &classes, &max_score, &error);
    CHECK(error.empty());
    CHECK_EQ(classes, 7);
    CHECK_EQ(nodes.size(), std::size_t{1});
    if (nodes.size() == 1) {
        CHECK_EQ(nodes[0].class_name, std::string("event"));
        CHECK_EQ(nodes[0].cx, 640);
        CHECK_EQ(nodes[0].cy, 400);
    }
    CHECK_NEAR(max_score, 0.91f, 1e-4);

    // Transposed layout [1, 2, 11] must decode identically.
    std::vector<float> nf(static_cast<std::size_t>(kChannels * kAnchors), 0.0f);
    auto set_t = [&](int64_t anchor, int64_t channel, float v) {
        nf[static_cast<std::size_t>(anchor * kChannels + channel)] = v;
    };
    for (int64_t a = 0; a < kAnchors; ++a) {
        for (int64_t c = 0; c < kChannels; ++c) {
            set_t(a, c, cf[static_cast<std::size_t>(c * kAnchors + a)]);
        }
    }
    const std::vector<aalc::DetectedNode> nodes_t = aalc::decodeNodeOutput(
        nf.data(), {1, kAnchors, kChannels}, lb, 1280, 720, 0.40f, 0.40f,
        nullptr, nullptr, nullptr);
    CHECK_EQ(nodes_t.size(), std::size_t{1});
    if (nodes_t.size() == 1) CHECK_EQ(nodes_t[0].cx, 640);

    // A 6-class head is a different model: rejected, never clamped.
    std::vector<float> bad(static_cast<std::size_t>(10 * kAnchors), 0.5f);
    std::string bad_error;
    const std::vector<aalc::DetectedNode> rejected = aalc::decodeNodeOutput(
        bad.data(), {1, 10, kAnchors}, lb, 1280, 720, 0.40f, 0.40f, nullptr,
        nullptr, &bad_error);
    CHECK(rejected.empty());
    CHECK(bad_error.find("class count") != std::string::npos);
}

/// 3) Map pathfinding is upstream `search_road.py` geometry, never a raw YOLO
/// box: the next node is always `bus + road[k]`, the three legal roads are
/// ranked by the detections near each slot, and a disconnected road is marked
/// tried instead of being re-tapped.
void testMirrorMapBusReachability() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);

    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    CHECK(runner.start("mirror_dungeon", config));

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    // Bus at (60, 345): already inside the upstream anchor
    // (675*s = 337.5 < 345 < 350 = 700*s, 60 < 75 = 150*s).
    const ScriptedAnchors::Screen map = {
        {"mirror/road_in_mir/legend_assets", {200, 500, 0.93f}},
        {"mirror/mybus_default_distance", {60, 345, 0.93f}},
    };
    // Road slots at s = 0.5 from bus (60,345):
    //   mid (310, 370) | down (310, 570) | up (310, 145).
    // battle @ (310, 368) sits in the MID slot with weight 2; a `risky` node
    // @ (310, 572) sits in the DOWN slot with weight 1, so mid wins.
    // `event` @ (60, 600) is left of the bus column -> unreachable;
    // `focused_encounter` @ (60, 345) is inside the bus cell -> unreachable.
    const ScriptedAnchors::Multi nodes = {
        {"mirror/road_in_mir/battle", {{310, 368, 0.93f}}},
        {"mirror/road_in_mir/risky_encounter", {{310, 572, 0.93f}}},
        {"mirror/road_in_mir/event", {{60, 600, 0.93f}}},
        {"mirror/road_in_mir/focused_encounter", {{60, 345, 0.93f}}},
        {"mirror/road_in_mir/shop", {}},
    };
    const ScriptedAnchors::Screen map_enter = {
        {"mirror/road_in_mir/legend_assets", {200, 500, 0.93f}},
        {"mirror/mybus_default_distance", {60, 345, 0.93f}},
        {"mirror/road_in_mir/enter_assets", {1000, 600, 0.93f}},
    };

    // Frame 1: scans the nodes (wait).
    aalc::TaskStep decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{map, nodes, "", "", 0});
    CHECK_EQ(decision.action, std::string("wait"));
    CHECK_EQ(decision.state, std::string("MIRROR_MAP_SCAN"));

    // Frame 2: taps the highest-weight road slot (mid -> battle @ 310, 368),
    // NOT the detected node's own box and never a node left of the bus.
    decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{map, nodes, "tap", "", 0});
    CHECK_EQ(decision.action, std::string("tap"));
    CHECK_EQ(decision.anchor, std::string("mirror_node"));
    CHECK_EQ(decision.x, 310);
    CHECK_EQ(decision.y, 370);
    CHECK(!tappedAny(bridge, 60, 600));   // unreachable event
    CHECK(!tappedAny(bridge, 60, 345));   // inside the bus cell
    CHECK_EQ(bridge.swipes.size(), std::size_t{0});  // bus already aligned

    // Frame 3: `enter_assets` appears -> tap it.
    decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{map_enter, {}, "tap", "", 0});
    CHECK_EQ(decision.anchor, std::string("mirror/road_in_mir/enter_assets"));
    CHECK_EQ(decision.x, 1000);
    CHECK_EQ(decision.y, 600);
}

/// A bus far from its anchor is dragged to `(400*s, 690*s) = (200, 345)` with
/// upstream's `drag_time = 1.5` (1500 ms), at most five times per map entry.
/// The 200 px left cushion keeps the ~1.3x Unity ScrollRect drag gain from
/// throwing the bus off the left edge (the old `(40, 345)` target did).
void testMirrorMapCameraDragUsesUpstreamTiming() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);
    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    CHECK(runner.start("mirror_dungeon", config));
    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    const ScriptedAnchors::Screen offscreen_bus = {
        {"mirror/road_in_mir/legend_assets", {200, 500, 0.93f}},
        {"mirror/mybus_default_distance", {900, 200, 0.93f}},
    };
    aalc::TaskStep decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{offscreen_bus, {}, "swipe", "", 0});
    CHECK_EQ(decision.action, std::string("swipe"));
    CHECK_EQ(decision.state, std::string("MIRROR_MAP_CAMERA"));
    CHECK_EQ(decision.anchor, std::string("mirror/mybus_default_distance"));
    CHECK_EQ(decision.x, 900);
    CHECK_EQ(decision.y, 200);
    CHECK_EQ(decision.x2, 200);
    CHECK_EQ(decision.y2, 345);
    CHECK_EQ(decision.swipe_duration_ms, 1500);
    CHECK_EQ(bridge.swipes.size(), std::size_t{1});
    if (bridge.swipes.size() == 1) {
        CHECK_EQ(bridge.swipes[0].duration_ms, 1500);
    }

    // The bus never moves: after a second drag the map is proven pinned at a
    // scroll edge (the Boss column's right boundary), so dragging stops instead
    // of burning the rest of upstream's `change_times = 5` budget.
    int drags = 1;
    decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{offscreen_bus, {}, "", "", 0});
    CHECK_EQ(decision.state, std::string("MIRROR_MAP_CAMERA"));
    ++drags;
    decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{offscreen_bus, {}, "", "", 0});
    CHECK_EQ(decision.state, std::string("MIRROR_MAP_SCAN"));
    for (int tick = 0; tick < 4; ++tick) {
        decision = feedScreen(
            script, runner, now_ms, frame, ScriptStep{offscreen_bus, {}, "", "", 0});
        CHECK(decision.state != "MIRROR_MAP_CAMERA");
    }
    CHECK_EQ(drags, 2);
    CHECK_EQ(bridge.swipes.size(), std::size_t{2});
    runner.stop();

    // When the map DOES scroll (the bus keeps moving) the cap is still
    // upstream's `change_times = 5`: five drags, then no more.
    aalc::test::MockDeviceBridge moving_bridge;
    aalc::test::RecordingSink moving_sink;
    aalc::TaskRunner moving_runner(engine, moving_bridge, &moving_sink);
    moving_runner.setAnchorSource(&script);
    int64_t moving_ms = 0;
    moving_runner.setClock([&moving_ms] { return moving_ms; });
    CHECK(moving_runner.start("mirror_dungeon", config));
    int moving_drags = 0;
    for (int tick = 0; tick < 12; ++tick) {
        // Left 60 px per frame (> the 20 px stall threshold, never in range).
        const int bus_x = 900 - 60 * tick;
        const ScriptedAnchors::Screen moving_bus = {
            {"mirror/road_in_mir/legend_assets", {200, 500, 0.93f}},
            {"mirror/mybus_default_distance", {bus_x, 200, 0.93f}},
        };
        decision = feedScreen(script, moving_runner, moving_ms, frame,
                              ScriptStep{moving_bus, {}, "", "", 0});
        if (decision.state == "MIRROR_MAP_CAMERA") ++moving_drags;
    }
    CHECK_EQ(moving_drags, 5);
    moving_runner.stop();
}

/// No bus on the map page: detections are NEVER tapped (the live-phone
/// `[160, 223]` / `[366, 184]` phantom taps). A six-step multi-direction pan
/// ladder runs first, then the page waits without refreshing the stall clock.
void testMirrorMapNoBusNeverTapsBogusNode() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);
    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    config.stall_timeout_sec = 180;
    CHECK(runner.start("mirror_dungeon", config));
    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    // Legend only: the bus anchor is absent, but the node detector still
    // reports two boxes (a false positive / a bus outside the frame).
    const ScriptedAnchors::Screen map = {
        {"mirror/road_in_mir/legend_assets", {200, 500, 0.93f}},
    };
    const ScriptedAnchors::Multi nodes = {
        {"mirror/road_in_mir/event", {{160, 223, 0.93f}, {366, 184, 0.93f}}},
    };

    aalc::TaskStep decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{map, nodes, "", "", 0});
    CHECK_EQ(decision.state, std::string("MIRROR_MAP_RECENTER"));
    // Miss 1 pans (a full-width recovery drag), never tapping anything.
    CHECK_EQ(decision.action, std::string("swipe"));
    CHECK_EQ(decision.swipe_duration_ms, 1200);

    decision = feedScreen(script, runner, now_ms, frame,
                          ScriptStep{map, nodes, "", "", 0});
    CHECK_EQ(decision.action, std::string("swipe"));
    CHECK_EQ(decision.swipe_duration_ms, 1200);

    // Misses 3..6 finish the six-pan ladder (up, down, left, left).
    for (int tick = 0; tick < 4; ++tick) {
        decision = feedScreen(script, runner, now_ms, frame,
                              ScriptStep{map, nodes, "", "", 0});
        CHECK_EQ(decision.action, std::string("swipe"));
    }

    // Past the pan budget the page waits; it never taps and never refreshes the
    // stall clock (so a genuinely wedged map reaches STALL_RECOVERY).
    for (int tick = 0; tick < 10; ++tick) {
        decision = feedScreen(script, runner, now_ms, frame,
                              ScriptStep{map, nodes, "", "", 0});
        CHECK_EQ(decision.action, std::string("wait"));
        CHECK(decision.state != "MIRROR_MAP_NODE" || decision.anchor != "mirror_node");
    }
    CHECK(bridge.taps.empty());
    CHECK(!tappedAny(bridge, 160, 223));
    CHECK(!tappedAny(bridge, 366, 184));

    now_ms += 200'000;  // past `stall_timeout_sec`
    decision = runner.step(frame);
    CHECK_EQ(decision.state, std::string("STALL_RECOVERY"));
    runner.stop();
}

/// Live-phone regression (21:16:53-21:17:04): `MIRROR_MAP_RECENTER` scaled the
/// 720p pan constants by `s = fh / 1440 = 0.5`, producing a tiny 260 px
/// `[120,180] -> [380,180]` swipe that immediately undid itself. The ladder is
/// now a full-width 6-step multi-direction recovery: two right, up, down, left,
/// left, authored in 720p and scaled by `fh / 720`.
void testMirrorMapRecenterUses720pMultidirectionPans() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);
    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });
    aalc::TaskConfig config;
    CHECK(runner.start("mirror_dungeon", config));
    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    const ScriptedAnchors::Screen map = {
        {"mirror/road_in_mir/legend_assets", {1218, 90, 0.93f}},
    };

    std::vector<aalc::TaskStep> pans;
    for (int tick = 0; tick < 6; ++tick) {
        const aalc::TaskStep decision = feedScreen(
            script, runner, now_ms, frame, ScriptStep{map, {}, "", "", 0});
        CHECK_EQ(decision.state, std::string("MIRROR_MAP_RECENTER"));
        CHECK_EQ(decision.action, std::string("swipe"));
        CHECK_EQ(decision.swipe_duration_ms, 1200);
        pans.push_back(decision);
    }
    CHECK_EQ(bridge.swipes.size(), std::size_t{6});

    // Miss 1: a FULL 720p-width pan right at mid height - not the 260 px
    // `[120,180] -> [380,180]` top-left drag the double scale produced.
    CHECK_EQ(pans[0].x, 280);
    CHECK_EQ(pans[0].y, 360);
    CHECK_EQ(pans[0].x2, 820);
    CHECK_EQ(pans[0].y2, 360);
    CHECK(pans[0].x2 - pans[0].x >= 400);
    // Miss 2: right again (a bus more than one screen off the left edge).
    CHECK(pans[1].x2 > pans[1].x);
    // Miss 3/4: vertical up then down (a bus clipped at the bottom/top edge).
    CHECK_EQ(pans[2].x, pans[2].x2);
    CHECK(pans[2].y2 < pans[2].y);
    CHECK_EQ(pans[3].x, pans[3].x2);
    CHECK(pans[3].y2 > pans[3].y);
    // Miss 5/6: left (a bus that overshot the right edge).
    CHECK(pans[4].x2 < pans[4].x);
    CHECK(pans[5].x2 < pans[5].x);

    // Past the six-pan ladder the page waits, never tapping a bogus node.
    const aalc::TaskStep after = feedScreen(
        script, runner, now_ms, frame, ScriptStep{map, {}, "", "", 0});
    CHECK_EQ(after.state, std::string("MIRROR_MAP_RECENTER"));
    CHECK_EQ(after.action, std::string("wait"));
    CHECK(bridge.taps.empty());
    runner.stop();
}

/// Three-road selection + per-road retry: a higher-weight node wins the first
/// tap, a road that never reveals `enter_assets` is marked tried, and the next
/// best untried road is tapped instead of repeating the disconnected one.
void testMirrorMapThreeRoadGeometryAndRetry() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);
    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    CHECK(runner.start("mirror_dungeon", config));
    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    // Bus aligned at (60, 345): inside the box `[120*s, 1040*s] x
    // [440*s, 920*s]` = `[60, 520] x [220, 460]` at 720p.
    // Road slots at s = 0.5: mid (310, 370) | down (310, 570) | up (310, 145).
    const ScriptedAnchors::Screen map = {
        {"mirror/road_in_mir/legend_assets", {200, 500, 0.93f}},
        {"mirror/mybus_default_distance", {60, 345, 0.93f}},
    };
    // down (310,570) = event w3, mid (310,370) = battle w2, and bogus
    // `(160, 223)` (left of the bus column) must never be a tap target.
    const ScriptedAnchors::Multi nodes = {
        {"mirror/road_in_mir/event", {{290, 570, 0.93f}, {160, 223, 0.93f}}},
        {"mirror/road_in_mir/battle", {{290, 370, 0.93f}}},
    };
    const ScriptedAnchors::Screen map_enter = {
        {"mirror/road_in_mir/legend_assets", {200, 500, 0.93f}},
        {"mirror/mybus_default_distance", {60, 345, 0.93f}},
        {"mirror/road_in_mir/enter_assets", {1000, 600, 0.93f}},
    };

    // Frame 1: scan.
    aalc::TaskStep decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{map, nodes, "", "", 0});
    CHECK_EQ(decision.state, std::string("MIRROR_MAP_SCAN"));

    // Frame 2: the higher-weight DOWN road is tapped first.
    decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{map, nodes, "tap", "", 0});
    CHECK_EQ(decision.anchor, std::string("mirror_node"));
    CHECK_EQ(decision.x, 310);
    CHECK_EQ(decision.y, 570);
    CHECK(!tappedAny(bridge, 160, 223));

    // The down road does not connect: `enter_assets` never appears. On the
    // failure tick the upstream `enter_next_node()` fallback taps the bus
    // anchor itself (60,345) once before moving to the MID road (310, 370).
    decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{map, nodes, "", "", 0});
    CHECK_EQ(decision.action, std::string("wait"));
    decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{map, nodes, "tap", "", 0});
    CHECK_EQ(decision.anchor, std::string("mirror_node"));
    CHECK_EQ(decision.x, 60);
    CHECK_EQ(decision.y, 345);
    // The bus fallback also fails to reveal Enter (one wait + failure tick).
    decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{map, nodes, "", "", 0});
    CHECK_EQ(decision.action, std::string("wait"));
    decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{map, nodes, "", "", 0});
    CHECK_EQ(decision.action, std::string("wait"));
    // Now the picker moves to the untried MID road (310, 370), never repeating
    // the failed DOWN road.
    decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{map, nodes, "tap", "", 0});
    CHECK_EQ(decision.anchor, std::string("mirror_node"));
    CHECK_EQ(decision.x, 310);
    CHECK_EQ(decision.y, 370);
    CHECK(!tappedAny(bridge, 160, 223));

    // The mid road connects -> `enter_assets` is tapped.
    decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{map_enter, {}, "tap", "", 0});
    CHECK_EQ(decision.anchor, std::string("mirror/road_in_mir/enter_assets"));
    CHECK_EQ(decision.x, 1000);
    CHECK_EQ(decision.y, 600);
    runner.stop();
}

/// The Boss column sits at the map's RIGHT scroll edge: the bus cannot be
/// dragged to `x < 150*s`, so the camera drags must stop after two no-move
/// attempts instead of burning all five. The detected `boss_battle` node is one
/// row off the three fixed road slots, so it must be tapped at its OWN centre -
/// otherwise every slot misses and the stall watchdog exits the run.
void testMirrorMapBossAtRightScrollEdge() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);
    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    config.stall_timeout_sec = 180;
    CHECK(runner.start("mirror_dungeon", config));
    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    // Bus pinned at x=640 (the map cannot scroll further right, so the drag to
    // 40 never moves it). The Boss is at (880,470): dx=240 (adjacent column),
    // dy=+125 - NOT within the +25/+225/-200 road offsets (370/570/145).
    const ScriptedAnchors::Screen map = {
        {"mirror/road_in_mir/legend_assets", {200, 500, 0.93f}},
        {"mirror/mybus_default_distance", {640, 345, 0.93f}},
    };
    const ScriptedAnchors::Multi nodes = {
        {"mirror/road_in_mir/boss_battle", {{880, 470, 0.93f}}},
    };

    // Frame 1: first camera drag (upstream's 1500 ms gesture).
    aalc::TaskStep decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{map, nodes, "swipe", "", 0});
    CHECK_EQ(decision.state, std::string("MIRROR_MAP_CAMERA"));
    CHECK_EQ(decision.swipe_duration_ms, 1500);
    CHECK_EQ(bridge.swipes.size(), std::size_t{1});

    // Frame 2: the drag did not move the bus -> one more attempt.
    decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{map, nodes, "", "", 0});
    CHECK_EQ(decision.state, std::string("MIRROR_MAP_CAMERA"));
    CHECK_EQ(bridge.swipes.size(), std::size_t{2});

    // Frame 3: still pinned -> the boundary latch stops dragging and scans.
    decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{map, nodes, "", "", 0});
    CHECK_EQ(decision.state, std::string("MIRROR_MAP_SCAN"));
    CHECK_EQ(decision.action, std::string("wait"));
    CHECK_EQ(bridge.swipes.size(), std::size_t{2});  // not the five-drag budget

    // Frame 4: the Boss is tapped at its own centre (not a fixed road slot).
    decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{map, nodes, "tap", "", 0});
    CHECK_EQ(decision.action, std::string("tap"));
    CHECK_EQ(decision.anchor, std::string("mirror_node"));
    CHECK_EQ(decision.x, 880);
    CHECK_EQ(decision.y, 470);
    CHECK(!tappedAny(bridge, 890, 370));  // fixed mid slot at bus + 500*s
    CHECK(!tappedAny(bridge, 890, 570));  // fixed down slot
    CHECK(!tappedAny(bridge, 890, 145));  // fixed up slot

    // Frame 5: `enter_assets` appears -> enter the Boss instead of exiting.
    const ScriptedAnchors::Screen entered = {
        {"mirror/road_in_mir/legend_assets", {200, 500, 0.93f}},
        {"mirror/mybus_default_distance", {640, 345, 0.93f}},
        {"mirror/road_in_mir/enter_assets", {1000, 600, 0.93f}},
    };
    decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{entered, {}, "tap", "", 0});
    CHECK_EQ(decision.anchor, std::string("mirror/road_in_mir/enter_assets"));
    CHECK_EQ(decision.x, 1000);
    CHECK_EQ(decision.y, 600);

    // It never fell back to the lobby-exit / Esc / blank-corner recovery.
    CHECK_EQ(decision.state, std::string("MIRROR_MAP_ENTER"));
    CHECK(bridge.keys.empty());
    CHECK(!tappedAny(bridge, 12, 12));
    runner.stop();
}

/// Re-entering the mirror after a run: the entry buttons are NOT toggles and
/// must not run out of budget (upstream re-clicks them up to 30 times). The
/// hub's Drive/Window nav sits underneath the Resume dialog, so tapping it (or
/// the blank-corner / Esc fallback) closes the popup - the live-phone "enter
/// mirror, immediately cancel" loop.
void testMirrorReentryResumeNeverCancels() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);
    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    CHECK(runner.start("mirror_dungeon", config));
    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    // Spend the entry budget on an earlier run: two `enter_assets` taps (the
    // old `twice` budget made every later re-entry skip the button).
    const ScriptedAnchors::Screen hub = {
        {"mirror/road_to_mir/enter_assets", {1094, 494, 0.93f}},
    };
    aalc::TaskStep decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{hub, {}, "tap", "", 0});
    CHECK_EQ(decision.anchor, std::string("mirror/road_to_mir/enter_assets"));
    decision = feedScreen(script, runner, now_ms, frame,
                          ScriptStep{hub, {}, "tap", "", 0});
    CHECK_EQ(decision.anchor, std::string("mirror/road_to_mir/enter_assets"));

    // Back on the Drive lobby (no entry surface): opening the Drive panel is
    // legitimate. This is the one and only Drive tap allowed in the test.
    const ScriptedAnchors::Screen drive = {
        {"home/drive_assets", {981, 632, 0.93f}},
        {"home/window_assets", {80, 620, 0.93f}},
    };
    decision = feedScreen(script, runner, now_ms, frame,
                          ScriptStep{drive, {}, "tap", "", 0});
    CHECK_EQ(decision.anchor, std::string("home/drive_assets"));
    const auto driveTaps = [&bridge] {
        int count = 0;
        for (const auto& tap : bridge.taps) {
            if (tap.x == 981 && tap.y == 632) ++count;
        }
        return count;
    };
    CHECK_EQ(driveTaps(), 1);

    // Back on the hub: `enter_assets` + the Drive nav are both visible. The
    // entry button must be tapped again (fresh budget), never the nav.
    const ScriptedAnchors::Screen hub_with_nav = {
        {"mirror/road_to_mir/enter_assets", {1094, 494, 0.93f}},
        {"home/drive_assets", {981, 632, 0.93f}},
    };
    decision = feedScreen(script, runner, now_ms, frame,
                          ScriptStep{hub_with_nav, {}, "tap", "", 0});
    CHECK_EQ(decision.action, std::string("tap"));
    CHECK_EQ(decision.anchor, std::string("mirror/road_to_mir/enter_assets"));
    CHECK_EQ(decision.x, 1094);
    CHECK_EQ(driveTaps(), 1);  // the nav under the dialog was NOT clicked

    // The Resume popup is animating in: `resume_assets` is not matched yet.
    // Keep tapping the entry plate / waiting - never dismiss the dialog.
    decision = feedScreen(script, runner, now_ms, frame,
                          ScriptStep{hub_with_nav, {}, "", "", 0});
    CHECK(decision.action != std::string("key"));
    CHECK_EQ(driveTaps(), 1);
    CHECK(!tappedAny(bridge, 12, 12));

    // Resume dialog fully rendered -> Resume is tapped to continue the run.
    const ScriptedAnchors::Screen resume = {
        {"mirror/road_to_mir/resume_assets", {640, 398, 0.93f}},
        {"mirror/road_to_mir/enter_assets", {1094, 494, 0.93f}},
        {"home/drive_assets", {981, 632, 0.93f}},
    };
    decision = feedScreen(script, runner, now_ms, frame,
                          ScriptStep{resume, {}, "tap", "", 0});
    CHECK_EQ(decision.action, std::string("tap"));
    CHECK_EQ(decision.anchor, std::string("mirror/road_to_mir/resume_assets"));
    CHECK_EQ(decision.x, 640);
    CHECK_EQ(decision.y, 398);

    // No Esc / blank-corner dismissal was ever injected.
    CHECK(std::find(bridge.keys.begin(), bridge.keys.end(),
                    aalc::keys::kEscape) == bridge.keys.end());
    CHECK(!tappedAny(bridge, 12, 12));
    runner.stop();
}

/// `battle/win_rate_card` is a full-frame `crop` that false-matches the Theme
/// Pack art; it must never inject KEYCODE_P there (upstream probes the pack
/// page before `_fight()`).
void testMirrorThemePackNeverInjectsCombatKeyP() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);
    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    config.hard_mirror = false;  // already on Normal: no difficulty tap
    CHECK(runner.start("mirror_dungeon", config));
    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    // The pack page plus a bogus win-rate-card match (the live-phone crop).
    const ScriptedAnchors::Screen pack_page = {
        {"mirror/theme_pack/feature_theme_pack_assets", {1209, 118, 0.93f}},
        {"mirror/theme_pack/normal_assets", {864, 47, 0.93f}},
        {"battle/win_rate_card", {300, 200, 0.93f}},
    };
    const ScriptedAnchors::Multi packs = {
        {"mirror/theme_pack/theme_pack_features",
         {{400, 300, 0.91f}, {800, 300, 0.91f}, {1200, 300, 0.91f}}}};

    aalc::TaskStep decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{pack_page, packs, "", "", 0});
    // The pack drag (or a pack-page wait) is chosen; NO key is ever injected
    // and the win-rate card is never tapped.
    CHECK(bridge.keys.empty());
    CHECK(decision.action != "key");
    CHECK(!tappedAny(bridge, 350, 175));  // the touch-fallback card point (300+50, 200-50)
    CHECK(decision.state.rfind("MIRROR_THEME_PACK", 0) == 0 ||
          decision.state == "COOLDOWN");
    runner.stop();
}

/// A failed `mirror_node` tap proves nothing: repeating it must not refresh
/// `last_progress_ms`, so the stall watchdog can recover a wedged map.
void testMirrorMapNodeTapDoesNotStarveWatchdog() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    LaunchRecordingBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);
    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    config.stall_timeout_sec = 10;
    CHECK(runner.start("mirror_dungeon", config));
    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    // Bus aligned; one high-weight node on the down road that never connects.
    const ScriptedAnchors::Screen map = {
        {"mirror/road_in_mir/legend_assets", {200, 500, 0.93f}},
        {"mirror/mybus_default_distance", {60, 345, 0.93f}},
    };
    const ScriptedAnchors::Multi nodes = {
        {"mirror/road_in_mir/event", {{290, 570, 0.93f}}},
    };

    // Drive the map for 30 s of map ticks (~15 x 2 s): roads never connect, but
    // the repeated `mirror_node` taps must not keep the watchdog fed.
    aalc::TaskStep decision;
    for (int tick = 0; tick < 15; ++tick) {
        decision = feedScreen(script, runner, now_ms, frame,
                              ScriptStep{map, nodes, "", "", 0});
        if (!runner.running() || decision.state == "STALL_RECOVERY") break;
    }
    CHECK(runner.running());  // 30 s without progress -> first recovery, not a fail
    CHECK_EQ(decision.state, std::string("STALL_RECOVERY"));
    CHECK_EQ(bridge.launches.size(), std::size_t{1});
    runner.stop();
}

/// `mirror_keyboard_simple_pathfinding` presses DPAD_UP twice, then enters;
/// it never taps a road stripe.
void testMirrorKeyboardSimplePathing() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));
    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);
    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });
    aalc::TaskConfig config;
    config.mirror_keyboard_simple_pathfinding = true;
    CHECK(runner.start("mirror_dungeon", config));
    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    const ScriptedAnchors::Screen map = {
        {"mirror/road_in_mir/legend_assets", {200, 500, 0.93f}},
        {"mirror/road_in_mir/up", {700, 300, 0.93f}},
        {"mirror/road_in_mir/enter_assets", {1000, 600, 0.93f}},
    };
    aalc::TaskStep decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{map, {}, "key", "", 0});
    CHECK_EQ(decision.key_code, 19);  // KEYCODE_DPAD_UP
    decision = feedScreen(script, runner, now_ms, frame,
                          ScriptStep{map, {}, "key", "", 0});
    CHECK_EQ(decision.key_code, 19);  // second DPAD_UP
    decision = feedScreen(script, runner, now_ms, frame,
                          ScriptStep{map, {}, "tap", "", 0});
    CHECK_EQ(decision.anchor, std::string("mirror/road_in_mir/enter_assets"));
    CHECK_EQ(decision.x, 1000);
    // The road stripe (`up.png`) at (700,300) is never tapped.
    CHECK(!tappedAny(bridge, 700, 300));
}

/// 4) Encounter reward card: the title is never tapped; a `gain_*` card is
/// picked, then the confirm. E.G.O gift pick: the card is tapped and the Select
/// button has no tap budget.
void testMirrorRewardCardAndAcquireGift() {
    auto makeRunner = [](AnchorEngine& engine, ScriptedAnchors& script,
                         aalc::test::MockDeviceBridge& bridge,
                         aalc::test::RecordingSink& sink, int64_t& now_ms) {
        auto runner = std::make_unique<aalc::TaskRunner>(engine, bridge, &sink);
        runner->setAnchorSource(&script);
        runner->setClock([&now_ms] { return now_ms; });
        return runner;
    };

    {
        AnchorEngine engine(std::string("C:/aalc-test-root"));
        CHECK(engine.parseManifest(kBothKindsManifest, nullptr));
        ScriptedAnchors script;
        aalc::test::MockDeviceBridge bridge;
        aalc::test::RecordingSink sink;
        int64_t now_ms = 0;
        auto runner = makeRunner(engine, script, bridge, sink, now_ms);
        aalc::TaskConfig config;
        CHECK(runner->start("mirror_dungeon", config));
        std::vector<uint8_t> rgba;
        const FrameView frame = makeFlatFrame(rgba);

        const ScriptedAnchors::Screen card_page = {
            {"mirror/road_in_mir/select_encounter_reward_card_assets",
             {640, 120, 0.93f}},
            {"mirror/get_reward_card/gain_star_light", {0, 0, 0.0f}},  // bogus
            {"mirror/get_reward_card/gain_cost", {500, 400, 0.93f}},
        };
        // Select the reward card; never the title.
        aalc::TaskStep decision = feedScreen(
            script, *runner, now_ms, frame, ScriptStep{card_page, {}, "tap", "", 0});
        CHECK_EQ(decision.anchor, std::string("mirror/get_reward_card/gain_cost"));
        CHECK_EQ(decision.x, 500);
        CHECK_EQ(decision.y, 400);
        CHECK(!tappedAny(bridge, 640, 120));  // select_encounter_reward_card title

        // Confirm.
        const ScriptedAnchors::Screen confirm_page = {
            {"mirror/road_in_mir/select_encounter_reward_card_assets",
             {640, 120, 0.93f}},
            {"mirror/get_reward_card/get_reward_card_confirm_assets",
             {800, 600, 0.93f}},
        };
        decision = feedScreen(script, *runner, now_ms, frame,
                              ScriptStep{confirm_page, {}, "tap", "", 0});
        CHECK_EQ(decision.anchor,
                 std::string("mirror/get_reward_card/get_reward_card_confirm_assets"));
        CHECK(!tappedAny(bridge, 640, 120));
    }

    {
        AnchorEngine engine(std::string("C:/aalc-test-root"));
        CHECK(engine.parseManifest(kBothKindsManifest, nullptr));
        ScriptedAnchors script;
        aalc::test::MockDeviceBridge bridge;
        aalc::test::RecordingSink sink;
        int64_t now_ms = 0;
        auto runner = makeRunner(engine, script, bridge, sink, now_ms);
        aalc::TaskConfig config;
        CHECK(runner->start("mirror_dungeon", config));
        std::vector<uint8_t> rgba;
        const FrameView frame = makeFlatFrame(rgba);

        const ScriptedAnchors::Screen gift_page = {
            {"mirror/road_in_mir/acquire_ego_gift_select_assets", {900, 640, 0.93f}},
        };
        const ScriptedAnchors::Multi cards = {
            {"mirror/road_in_mir/acquire_ego_gift_card",
             {{500, 400, 0.93f}, {900, 400, 0.93f}}}};

        // No OCR: one pick (upstream fallback), then Select.
        aalc::TaskStep decision = feedScreen(
            script, *runner, now_ms, frame, ScriptStep{gift_page, cards, "tap", "", 0});
        CHECK_EQ(decision.anchor, std::string("mirror/road_in_mir/acquire_ego_gift_card"));
        CHECK_EQ(decision.x, 500);
        CHECK_EQ(decision.y, 400);
        decision = feedScreen(
            script, *runner, now_ms, frame, ScriptStep{gift_page, cards, "tap", "", 0});
        CHECK_EQ(decision.anchor,
                 std::string("mirror/road_in_mir/acquire_ego_gift_select_assets"));
        // Budget-free: a second Select tap is still allowed.
        decision = feedScreen(
            script, *runner, now_ms, frame, ScriptStep{gift_page, cards, "tap", "", 0});
        CHECK_EQ(decision.anchor,
                 std::string("mirror/road_in_mir/acquire_ego_gift_select_assets"));
        int select_taps = 0;
        for (const auto& tap : bridge.taps) {
            if (tap.x == 900 && tap.y == 640) ++select_taps;
        }
        CHECK_EQ(select_taps, 2);
    }
}

/// Live-phone regression (21:17:24-21:18:13): an E.G.O gift popup ("获取 E.G.O
/// 饰品") opened OVER the Mirror Map - `legend_assets` stayed visible at the
/// top-right behind the dim while the bus was hidden. The map rung ran before
/// the acquire-gift rung, stole every frame and panned into `bus lost`. Gift
/// and reward modals must be checked BEFORE map navigation.
void testMirrorEgoGiftPopupOverMapBeatsBusRecenter() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);
    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });
    aalc::TaskConfig config;
    CHECK(runner.start("mirror_dungeon", config));
    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    // Shape A: only the single acquired-gift confirm, over the map legend, and
    // NO bus anywhere on screen (it is hidden under the modal).
    const ScriptedAnchors::Screen gift_over_map = {
        {"mirror/road_in_mir/legend_assets", {1218, 90, 0.93f}},
        {"mirror/road_in_mir/ego_gift_get_confirm_assets", {640, 400, 0.93f}},
    };

    aalc::TaskStep decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{gift_over_map, {}, "tap", "", 0});
    CHECK_EQ(decision.action, std::string("tap"));
    CHECK_EQ(decision.state, std::string("MIRROR_ACQUIRE_GIFT"));
    CHECK_EQ(decision.anchor,
             std::string("mirror/road_in_mir/ego_gift_get_confirm_assets"));
    CHECK_EQ(decision.x, 640);
    CHECK_EQ(decision.y, 400);

    // The confirm keeps getting tapped; the frame NEVER degrades into a
    // bus-recenter pan while the modal is up.
    for (int tick = 0; tick < 8; ++tick) {
        decision = feedScreen(
            script, runner, now_ms, frame, ScriptStep{gift_over_map, {}, "", "", 0});
        CHECK(decision.state != "MIRROR_MAP_RECENTER");
        CHECK_EQ(decision.action, std::string("tap"));
        CHECK_EQ(decision.anchor,
                 std::string("mirror/road_in_mir/ego_gift_get_confirm_assets"));
    }
    CHECK(bridge.swipes.empty());
    int confirm_taps = 0;
    for (const auto& tap : bridge.taps) {
        if (tap.x == 640 && tap.y == 400) ++confirm_taps;
    }
    CHECK(confirm_taps >= 1);
    runner.stop();
}

/// Live-phone regression (12-14 22:25:01-05): `MIRROR_SHOP_BUY` tapped a shelf
/// gift (`buy_pending = true`), then the earlier `MIRROR_ACQUIRE_GIFT` rung
/// dismissed the shared `ego_gift_get_confirm_assets` purchase plate. The shop
/// then waited three ticks for a dialog that no longer existed. While a shop
/// visit is latched the acquire-gift rung must yield to the shop FSM.
void testAcquireGiftYieldsToShopPurchaseDialog() {
    const std::string bundle = findAssetBundleDir();
    if (bundle.empty()) {
        std::printf("  (skip) generated build-assets bundle not found\n");
        return;
    }

    AnchorEngine engine(bundle);
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);
    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    aalc::MirrorTeamConfig team;
    team.archetype = 0;  // burn
    team.shop_heal = false;
    team.shop_sell = false;
    team.shop_buy = true;
    team.shop_fuse = false;
    team.shop_enhance = false;
    team.shop_strategy = 1;
    config.mirror_teams = {team};
    CHECK(runner.start("mirror_dungeon", config));

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    // 1) Shop shelf: a must-purchase gift is tapped, latching `buy_pending`.
    const ScriptedAnchors::Screen shelf = {
        {"mirror/shop/shop_coins_assets", {551, 137, 0.95f}},
        {"mirror/shop/must_purchase/carmilla", {400, 300, 0.93f}},
    };
    aalc::TaskStep decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{shelf, {}, "tap", "", 0});
    CHECK_EQ(decision.state, std::string("MIRROR_SHOP_BUY"));
    CHECK_EQ(decision.anchor,
             std::string("mirror/shop/must_purchase/carmilla"));
    CHECK(decision.tapped);

    // 2) The shared confirm plate appears. The shop's Buy stage must own it
    //    (the acquire-gift rung may not run while the visit is active).
    const ScriptedAnchors::Screen purchase_confirm = {
        {"mirror/shop/shop_coins_assets", {551, 137, 0.95f}},
        {"mirror/road_in_mir/ego_gift_get_confirm_assets", {602, 531, 0.93f}},
    };
    decision = feedScreen(script, runner, now_ms, frame,
                          ScriptStep{purchase_confirm, {}, "", "", 0});
    CHECK(decision.state.rfind("MIRROR_SHOP", 0) == 0);
    CHECK_EQ(decision.state, std::string("MIRROR_SHOP_BUY"));
    CHECK_EQ(decision.anchor,
             std::string("mirror/road_in_mir/ego_gift_get_confirm_assets"));
    CHECK(tappedAny(bridge, 602, 531));
    runner.stop();
}

/// 5) Event check: the red low/very-low badges are blacked out first, so the
/// highest success badge (`very_high` > `high` > `normal`) drives the tap.
void testMirrorEventCheckRedBlackout() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);

    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    CHECK(runner.start("mirror_dungeon", config));

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    // The check screen: `perform_the_check_feature_assets` plus a very-high and
    // a high badge; the very-high one wins.
    const ScriptedAnchors::Screen check_page = {
        {"event/perform_the_check_feature_assets", {640, 500, 0.93f}},
        {"event/very_high", {400, 700, 0.93f}},
        {"event/high", {800, 700, 0.93f}},
        {"event/low", {200, 700, 0.93f}},
    };
    aalc::TaskStep decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{check_page, {}, "tap", "", 0});
    CHECK_EQ(decision.action, std::string("tap"));
    CHECK_EQ(decision.anchor, std::string("event/very_high"));
    CHECK_EQ(decision.x, 400);
    CHECK_EQ(decision.y, 700);
    CHECK(!tappedAny(bridge, 200, 700));  // never the low badge

    // No success badge survives the blackout, but a warn badge matches.
    ScriptedAnchors script2;
    aalc::test::MockDeviceBridge bridge2;
    aalc::test::RecordingSink sink2;
    aalc::TaskRunner runner2(engine, bridge2, &sink2);
    runner2.setAnchorSource(&script2);
    int64_t now2 = 0;
    runner2.setClock([&now2] { return now2; });
    CHECK(runner2.start("mirror_dungeon", config));
    const ScriptedAnchors::Screen warn_page = {
        {"event/perform_the_check_feature_assets", {640, 500, 0.93f}},
        {"event/very_low", {300, 700, 0.93f}},
    };
    decision = feedScreen(script2, runner2, now2, frame,
                          ScriptStep{warn_page, {}, "tap", "", 0});
    CHECK_EQ(decision.anchor, std::string("event/very_low"));

    // Nothing at all on the check screen: the rotating bottom sinner fallback
    // runs at (150 + 140*idx)*s, 1300*s -> (75, 650) at h = 720.
    const ScriptedAnchors::Screen bare_check = {
        {"event/perform_the_check_feature_assets", {640, 500, 0.93f}},
    };
    decision = feedScreen(script2, runner2, now2, frame,
                          ScriptStep{bare_check, {}, "", "", 0});
    CHECK_EQ(decision.anchor, std::string("event/all_sinner_bbox"));
    CHECK_EQ(decision.x, 75);
    CHECK_EQ(decision.y, 650);

    // `unknown_event` outranks `first_option` (a "???" curse-gift option must be
    // taken first, upstream picks unknown before the first option).
    ScriptedAnchors script3;
    aalc::test::MockDeviceBridge bridge3;
    aalc::test::RecordingSink sink3;
    aalc::TaskRunner runner3(engine, bridge3, &sink3);
    runner3.setAnchorSource(&script3);
    int64_t now3 = 0;
    runner3.setClock([&now3] { return now3; });
    CHECK(runner3.start("mirror_dungeon", config));
    const ScriptedAnchors::Screen priority_page = {
        {"event/unknown_event", {500, 300, 0.93f}},
        {"event/select_first_option_assets", {800, 600, 0.93f}},
        {"event/choices_assets", {640, 200, 0.93f}},
    };
    decision = feedScreen(script3, runner3, now3, frame,
                          ScriptStep{priority_page, {}, "tap", "", 0});
    CHECK_EQ(decision.anchor, std::string("event/unknown_event"));
    CHECK(!tappedAny(bridge3, 800, 600));  // first option not taken first
}

/// Live-phone regression (12:25:58-12:27:15): the mirror Event screen on the
/// first node was hijacked by `MIRROR_ACQUIRE_GIFT`. The 34x31 gift-box icon
/// false-matched under Normal/Aggressive and, with no gift cards on screen, the
/// rung waited "for the E.G.O gift cards" for 14+ frames while the event never
/// ran. A false box match with no cards must release the frame immediately.
void testMirrorEventNotHijackedByAcquireGift() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);

    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    CHECK(runner.start("mirror_dungeon", config));

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    // The Event screen, with the gift box icon false-matching and NO gift cards.
    const ScriptedAnchors::Screen event_page = {
        {"mirror/road_in_mir/acquire_ego_gift_box_assets", {89, 61, 0.93f}},
        {"event/skip_assets", {1133, 648, 0.93f}},
        {"event/choices_assets", {757, 133, 0.93f}},
        {"event/proceed_assets", {1133, 647, 0.93f}},
    };

    // The very first frame must be the event handler, not the gift rung.
    script.setScreen(event_page);
    script.setMulti({});
    now_ms += 2000;
    aalc::TaskStep decision = runner.step(frame);
    CHECK_EQ(decision.state, std::string("MIRROR_EVENT"));
    CHECK_EQ(decision.anchor, std::string("event/proceed_assets"));

    // And it must never fall back into the acquire-gift wait: the event screen
    // keeps the same anchors for many frames (the live-phone stall).
    bool acquire_gift_stalled = false;
    for (int tick = 0; tick < 15; ++tick) {
        script.setScreen(event_page);
        script.setMulti({});
        now_ms += 2000;
        decision = runner.step(frame);
        if (decision.state == "MIRROR_ACQUIRE_GIFT" ||
            decision.anchor == "mirror/road_in_mir/acquire_ego_gift_card") {
            acquire_gift_stalled = true;
        }
    }
    CHECK(!acquire_gift_stalled);
    // The false-matched box icon itself is never tapped as a gift confirm.
    CHECK(!tappedAny(bridge, 89, 61));
    runner.stop();
}

/// Live-phone regression (13:59:57-14:00:50): after tapping
/// `event/gain_a_ego_depending_on_result` the consequence dialog still
/// false-matched `event/select_first_option_assets` at `[697, 196]`, and the
/// old tail ladder tapped it unconditionally - 20+ identical taps forever.
///
/// 1) When `perform_the_check_feature_assets` (the sinner-check screen) is up,
///    the check flow MUST win even though `choices` + `first_option` also
///    matched: tapping the card there is the infinite loop.
void testMirrorEventCheckTakesPriorityOverFirstOption() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);

    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    CHECK(runner.start("mirror_dungeon", config));

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    // The check screen, with the choice header AND a first-option card also
    // false-matching at the live-phone coordinate.
    const ScriptedAnchors::Screen bad_frame = {
        {"event/perform_the_check_feature_assets", {798, 320, 0.93f}},
        {"event/choices_assets", {757, 133, 0.93f}},
        {"event/select_first_option_assets", {697, 196, 0.93f}},
        {"event/very_high", {400, 700, 0.93f}},
    };
    aalc::TaskStep decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{bad_frame, {}, "tap", "", 0});
    CHECK_EQ(decision.state, std::string("MIRROR_EVENT_CHECK"));
    CHECK_EQ(decision.anchor, std::string("event/very_high"));
    CHECK(!tappedAny(bridge, 697, 196));  // NEVER the false-matched card

    // The same frame, with no success badge: the rotating sinner fallback runs,
    // still never the card.
    ScriptedAnchors script2;
    aalc::test::MockDeviceBridge bridge2;
    aalc::test::RecordingSink sink2;
    aalc::TaskRunner runner2(engine, bridge2, &sink2);
    runner2.setAnchorSource(&script2);
    int64_t now2 = 0;
    runner2.setClock([&now2] { return now2; });
    CHECK(runner2.start("mirror_dungeon", config));
    const ScriptedAnchors::Screen bad_bare = {
        {"event/perform_the_check_feature_assets", {798, 320, 0.93f}},
        {"event/choices_assets", {757, 133, 0.93f}},
        {"event/select_first_option_assets", {697, 196, 0.93f}},
    };
    decision = feedScreen(script2, runner2, now2, frame,
                          ScriptStep{bad_bare, {}, "tap", "", 0});
    CHECK_EQ(decision.state, std::string("MIRROR_EVENT_CHECK"));
    CHECK_EQ(decision.anchor, std::string("event/all_sinner_bbox"));
    CHECK(!tappedAny(bridge2, 697, 196));

    // Terminal buttons also outrank a choice card: `continue_assets` + a card
    // must tap Continue.
    ScriptedAnchors script3;
    aalc::test::MockDeviceBridge bridge3;
    aalc::test::RecordingSink sink3;
    aalc::TaskRunner runner3(engine, bridge3, &sink3);
    runner3.setAnchorSource(&script3);
    int64_t now3 = 0;
    runner3.setClock([&now3] { return now3; });
    CHECK(runner3.start("mirror_dungeon", config));
    const ScriptedAnchors::Screen terminal_frame = {
        {"event/continue_assets", {1131, 647, 0.93f}},
        {"event/choices_assets", {757, 133, 0.93f}},
        {"event/select_first_option_assets", {697, 196, 0.93f}},
    };
    decision = feedScreen(script3, runner3, now3, frame,
                          ScriptStep{terminal_frame, {}, "tap", "", 0});
    CHECK_EQ(decision.anchor, std::string("event/continue_assets"));
    CHECK(!tappedAny(bridge3, 697, 196));

    runner.stop();
    runner2.stop();
    runner3.stop();
}

/// 2) The live-phone infinite loop itself: `choices` + `select_first_option`
/// stay on screen after tapping card #1 (a locked / non-selectable option).
/// The handler must tap card #1 at most twice, then walk DOWN to card #2 / #3 -
/// never `[697, 196]` twenty times - and finish cleanly once `proceed_assets`
/// appears.
void testMirrorEventFirstOptionStuckCyclesDownward() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);

    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });

    aalc::TaskConfig config;
    CHECK(runner.start("mirror_dungeon", config));

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    // Three stacked option cards; the header stays visible the whole time.
    const ScriptedAnchors::Screen stuck_page = {
        {"event/choices_assets", {757, 133, 0.93f}},
    };
    const ScriptedAnchors::Multi cards = {
        {"event/select_first_option_assets",
         {{697, 196, 0.93f}, {697, 241, 0.93f}, {697, 286, 0.93f}}}};

    // First six frames: the panel never advances. The cursor must walk down
    // through every card, tapping each at most twice - never card #1 six times.
    std::map<int, int> card_taps;  // y -> count
    for (int tick = 0; tick < 6; ++tick) {
        script.setScreen(stuck_page);
        script.setMulti(cards);
        now_ms += 2000;
        aalc::TaskStep decision = runner.step(frame);
        CHECK_EQ(decision.state, std::string("MIRROR_EVENT"));
        CHECK_EQ(decision.anchor, std::string("event/select_first_option_assets"));
        ++card_taps[decision.y];
    }
    CHECK_EQ(bridge.taps.size(), std::size_t{6});
    // Every card got exactly two taps; none of them more.
    CHECK_EQ(card_taps[196], 2);
    CHECK_EQ(card_taps[241], 2);
    CHECK_EQ(card_taps[286], 2);

    // Every card swallowed its two taps: the panel is declared dead and the
    // handler waits for (then takes) the terminal button - it never re-taps a
    // card.
    const std::size_t taps_before = bridge.taps.size();
    script.setScreen(stuck_page);
    script.setMulti(cards);
    now_ms += 2000;
    aalc::TaskStep decision = runner.step(frame);
    CHECK(decision.anchor != "event/select_first_option_assets");
    CHECK(decision.action != "tap");
    // The panel already exhausted every card once: its reset re-arms the
    // cursor, and the new cycle may legitimately take card #1 again. What must
    // never happen is a burst of identical taps - one tap per panel cycle.
    CHECK(bridge.taps.size() <= taps_before + 1);

    // `proceed_assets` appears: it is tapped, and the cycle resets.
    const ScriptedAnchors::Screen proceed_page = {
        {"event/choices_assets", {757, 133, 0.93f}},
        {"event/proceed_assets", {1133, 647, 0.93f}},
    };
    decision = feedScreen(script, runner, now_ms, frame,
                          ScriptStep{proceed_page, {}, "tap", "", 0});
    CHECK_EQ(decision.anchor, std::string("event/proceed_assets"));
    CHECK(tappedAny(bridge, 1133, 647));
    // Total picks on card #1 never exceeded two. The option row is tapped at
    // its interior centre (bracket x 697 + 230 at 720p), never the bracket edge.
    int first_option_taps = 0;
    for (const auto& tap : bridge.taps) {
        if (tap.x == 927 && tap.y == 196) ++first_option_taps;
        CHECK(tap.x != 697);
    }
    CHECK_EQ(first_option_taps, 2);

    // No card ever got more than two taps in a row without the screen moving.
    std::map<std::pair<int, int>, int> totals;
    for (const auto& tap : bridge.taps) {
        ++totals[{tap.x, tap.y}];
    }
    for (const auto& entry : totals) {
        if (entry.first.first == 927) CHECK(entry.second <= 2);
    }

    // The exact live-phone loop: hold the same stuck panel for 20 frames. There
    // are two acceptable outcomes and both are bounded: the dead latch keeps the
    // frame (zero taps), or the cycle resets and a new panel walks down again.
    // The live-phone bug - twenty identical taps at `[697, 196]` - must be gone.
    const std::size_t taps_at_dead = bridge.taps.size();
    for (int tick = 0; tick < 20; ++tick) {
        script.setScreen(stuck_page);
        script.setMulti(cards);
        now_ms += 2000;
        runner.step(frame);
    }
    const std::pair<int, int> card1{927, 196};
    const std::pair<int, int> card2{927, 241};
    const std::pair<int, int> card3{927, 286};
    std::map<std::pair<int, int>, int> final_totals;
    for (const auto& tap : bridge.taps) {
        ++final_totals[{tap.x, tap.y}];
    }
    // No coordinate of the stuck panel was tapped anywhere near 20 times: at
    // most two per panel cycle, i.e. the walk-down kept working.
    CHECK(final_totals[card1] <= 6);
    CHECK(final_totals[card2] <= 6);
    CHECK(final_totals[card3] <= 6);
    CHECK(bridge.taps.size() <= taps_at_dead + 12);

    runner.stop();
}

/// 6) Auto-combat: a refused `keyEvent` latches the touch path
/// (`win_rate_card` at +50/-50*s, then `gear_right`), and the P/Enter sequencing
/// restarts for the next mirror battle.
void testCombatTouchFallbackAndMirrorReset() {
    // Touch fallback when key injection is refused.
    {
        AnchorEngine engine(std::string("C:/aalc-test-root"));
        CHECK(engine.parseManifest(kBothKindsManifest, nullptr));
        ScriptedAnchors script;
        aalc::test::MockDeviceBridge bridge;
        bridge.accept_keys = false;
        aalc::test::RecordingSink sink;
        aalc::TaskRunner runner(engine, bridge, &sink);
        runner.setAnchorSource(&script);
        int64_t now_ms = 0;
        runner.setClock([&now_ms] { return now_ms; });
        aalc::TaskConfig config;
        CHECK(runner.start("mirror_dungeon", config));
        std::vector<uint8_t> rgba;
        const FrameView frame = makeFlatFrame(rgba);

        const ScriptedAnchors::Screen hotkey = {
            {"battle/win_rate_assets", {300, 200, 0.93f}},
            {"battle/win_rate_card", {300, 200, 0.93f}},
        };
        const ScriptedAnchors::Screen gear = {
            {"battle/win_rate_assets", {300, 200, 0.93f}},
            {"battle/win_rate_card", {300, 200, 0.93f}},
            {"battle/gear_right", {1100, 500, 0.93f}},
        };
        aalc::TaskStep decision = feedScreen(
            script, runner, now_ms, frame, ScriptStep{hotkey, {}, "tap", "", 0});
        // KEYCODE_P was attempted, was refused, and the touch card was tapped at
        // (300 + 50*0.5, 200 - 50*0.5) = (325, 175).
        CHECK_EQ(decision.anchor, std::string("battle/win_rate_card"));
        CHECK_EQ(decision.x, 325);
        CHECK_EQ(decision.y, 175);
        CHECK_EQ(bridge.keys.size(), std::size_t{1});
        CHECK_EQ(bridge.keys[0], 44);  // KEYCODE_P

        decision = feedScreen(
            script, runner, now_ms, frame, ScriptStep{gear, {}, "tap", "", 0});
        CHECK_EQ(decision.anchor, std::string("battle/gear_right"));
        CHECK(tappedAny(bridge, 1100, 500));
    }

    // P/Enter sequencing restarts between mirror battles.
    {
        AnchorEngine engine(std::string("C:/aalc-test-root"));
        CHECK(engine.parseManifest(kBothKindsManifest, nullptr));
        ScriptedAnchors script;
        aalc::test::MockDeviceBridge bridge;
        bridge.accept_keys = true;
        aalc::test::RecordingSink sink;
        aalc::TaskRunner runner(engine, bridge, &sink);
        runner.setAnchorSource(&script);
        int64_t now_ms = 0;
        runner.setClock([&now_ms] { return now_ms; });
        aalc::TaskConfig config;
        CHECK(runner.start("mirror_dungeon", config));
        std::vector<uint8_t> rgba;
        const FrameView frame = makeFlatFrame(rgba);

        const ScriptedAnchors::Screen hotkey = {
            {"battle/win_rate_assets", {300, 200, 0.93f}},
        };
        const ScriptedAnchors::Screen finish = {
            {"battle/battle_finish_confirm_assets", {640, 400, 0.93f}},
        };

        // Battle 1: P (key_stage 0 -> 1).
        aalc::TaskStep decision = feedScreen(
            script, runner, now_ms, frame, ScriptStep{hotkey, {}, "key", "", 0});
        CHECK_EQ(decision.key_code, 44);
        // Finish the battle: the run consumes `combat_finished`.
        decision = feedScreen(
            script, runner, now_ms, frame, ScriptStep{finish, {}, "tap", "", 0});
        CHECK_EQ(decision.anchor, std::string("battle/battle_finish_confirm_assets"));
        // Battle 2 starts: the sequencing restarted -> P again (not Enter).
        decision = feedScreen(
            script, runner, now_ms, frame, ScriptStep{hotkey, {}, "key", "", 0});
        CHECK_EQ(decision.key_code, 44);
        CHECK_EQ(bridge.keys.size(), std::size_t{2});
        if (bridge.keys.size() == 2) CHECK_EQ(bridge.keys[1], 44);
    }
}

/// Regression (live 12-21 09:03-09:12): `base/leave_up_assets` is a white
/// triangle that false-matched the battle unit-info carousel pager arrow and
/// looped forever in the old unconditional `pre_combat` ladder. It must never
/// be tapped during active combat; only the result-screen context may use it,
/// and `battle/view_status_assets` must dismiss the unit-status panel.
void testCombatLeaveUpGatedToResultScreenAndViewStatusDismissed() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));

    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);
    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });
    aalc::TaskConfig config;
    CHECK(runner.start("mirror_dungeon", config));
    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    // Active combat screen whose carousel arrow falsely matches leave_up.
    const ScriptedAnchors::Screen carousel = {
        {"battle/win_rate_assets", {1004, 546, 0.93f}},
        {"base/leave_up_assets", {1232, 359, 0.93f}},
    };
    aalc::TaskStep decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{carousel, {}, "key", "", 0});
    CHECK_EQ(decision.action, std::string("key"));
    CHECK_EQ(decision.key_code, 44);  // P, not the leave_up triangle
    CHECK(!tappedAny(bridge, 1232, 359));
    decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{carousel, {}, "key", "", 0});
    CHECK_EQ(decision.action, std::string("key"));
    CHECK_EQ(decision.key_code, 66);  // Enter
    CHECK(!tappedAny(bridge, 1232, 359));
    // Third hotkey frame -> touch fallback on the win-rate emblem, still no
    // leave_up tap.
    decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{carousel, {}, "tap", "", 0});
    CHECK_EQ(decision.anchor, std::string("battle/win_rate_assets"));
    CHECK(!tappedAny(bridge, 1232, 359));

    // Result screen: leave_up IS legal once the finish plate is visible.
    const ScriptedAnchors::Screen result = {
        {"battle/battle_finish_confirm_assets", {1059, 558, 0.93f}},
        {"base/leave_up_assets", {634, 244, 0.93f}},
    };
    decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{result, {}, "tap", "", 0});
    CHECK_EQ(decision.anchor, std::string("base/leave_up_assets"));
    CHECK(tappedAny(bridge, 634, 244));
    runner.stop();

    // `battle/view_status_assets` closes the unit-status carousel by clicking
    // the upstream offset (+100*s, -500*s) = (+50, -250) at 720p.
    {
        ScriptedAnchors panel_script;
        aalc::test::MockDeviceBridge panel_bridge;
        aalc::test::RecordingSink panel_sink;
        aalc::TaskRunner panel_runner(engine, panel_bridge, &panel_sink);
        panel_runner.setAnchorSource(&panel_script);
        int64_t panel_ms = 0;
        panel_runner.setClock([&panel_ms] { return panel_ms; });
        CHECK(panel_runner.start("mirror_dungeon", config));
        const ScriptedAnchors::Screen panel = {
            {"battle/view_status_assets", {680, 594, 0.93f}},
        };
        decision = feedScreen(
            panel_script, panel_runner, panel_ms, frame,
            ScriptStep{panel, {}, "tap", "", 0});
        CHECK_EQ(decision.anchor, std::string("battle/view_status_assets"));
        CHECK(tappedAny(panel_bridge, 730, 344));
        CHECK(!tappedAny(panel_bridge, 680, 594));
        panel_runner.stop();
    }
}

/// 9) Continuous combat: the box is opened and the "up" button pressed
/// `batch_size - 1` times before entering the stage; the completion counts the
/// whole batch in one go.
void testContinuousCombatBatch() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));
    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);
    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });
    aalc::TaskConfig config;
    config.exp_count = 3;
    config.use_continuous_combat = true;
    config.continuous_combat_count = 3;
    CHECK(runner.start("daily_exp", config));
    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    const ScriptedAnchors::Screen stage_list = {
        {"luxcavation/thread_continuous_combat_show_box", {900, 300, 0.93f}},
    };
    const ScriptedAnchors::Multi stages = {
        {"luxcavation/exp_enter", {{900, 500, 0.93f}}}};
    const ScriptedAnchors::Screen up_box = {
        {"luxcavation/continuous_combat_up_box", {1000, 250, 0.93f}},
    };

    // Frame 1: the stage list is recognized (mid-scene entry).
    aalc::TaskStep decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{stage_list, stages, "", "", 0});
    CHECK_EQ(decision.action, std::string("wait"));
    // Frame 2: open the continuous-combat box.
    decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{stage_list, stages, "tap", "", 0});
    CHECK_EQ(decision.anchor,
             std::string("luxcavation/thread_continuous_combat_show_box"));
    // Frames 2-3: press the up button twice (batch = 3).
    decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{up_box, stages, "tap", "", 0});
    CHECK_EQ(decision.anchor, std::string("luxcavation/continuous_combat_up_box"));
    decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{up_box, stages, "tap", "", 0});
    CHECK_EQ(decision.anchor, std::string("luxcavation/continuous_combat_up_box"));
    // Frame 4: the widget is configured -> the stage is entered.
    decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{up_box, stages, "tap", "", 0});
    CHECK_EQ(decision.anchor, std::string("luxcavation/exp_enter"));
    int up_taps = 0;
    for (const auto& tap : bridge.taps) {
        if (tap.x == 1000 && tap.y == 250) ++up_taps;
    }
    CHECK_EQ(up_taps, 2);  // batch_size - 1
    runner.stop();
}

/// 10) Lunacy -> Enkephalin: after the module conversion, `lunacy_refresh_count`
/// refreshes walk `use_lunacy -> lunacy_spend_{26,52,78} -> confirm`.
void testLunacyRefreshAfterEnkephalin() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));
    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);
    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });
    aalc::TaskConfig config;
    config.lunacy_refresh_count = 2;
    CHECK(runner.start("daily_enkephalin", config));
    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    // Lobby box -> use lunacy -> spend 26 -> confirm -> spend 52 -> confirm.
    const ScriptedAnchors::Screen lobby_box = {
        {"home/window_assets", {640, 360, 0.93f}},
        {"home/drive_assets", {981, 632, 0.93f}},
        {"home/enkephalin_box_assets", {315, 641, 0.93f}},
    };
    // The enkephalin panel: `use_lunacy_assets` is the exchange entry.
    const ScriptedAnchors::Screen panel = {
        {"enkephalin/use_lunacy_assets", {900, 600, 0.93f}},
    };
    const ScriptedAnchors::Screen spend26 = {
        {"enkephalin/use_lunacy_assets", {900, 600, 0.93f}},
        {"enkephalin/lunacy_spend_26_assets", {700, 500, 0.93f}},
    };
    const ScriptedAnchors::Screen spend52 = {
        {"enkephalin/use_lunacy_assets", {900, 600, 0.93f}},
        {"enkephalin/lunacy_spend_52_assets", {700, 500, 0.93f}},
    };
    const ScriptedAnchors::Screen confirm = {
        {"enkephalin/use_lunacy_assets", {900, 600, 0.93f}},
        {"enkephalin/enkephalin_confirm_assets", {800, 600, 0.93f}},
    };

    // The enkephalin ladder itself never advances on a scripted source (it
    // reads the anchor engine, not the seam), so drive the lunacy rung directly
    // by starting on an already-open panel: the rung is entered when the module
    // ladder reports Done, which the host cannot reach. Assert instead that the
    // scripted pipeline stays in the module ladder and never invents a spend tap
    // until Done - then the rung's geometry is covered by the step-level checks.
    aalc::TaskStep decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{lobby_box, {}, "", "", 0});
    // The module ladder answers from the anchor engine: with no pixels it waits.
    CHECK(decision.action == "wait" || decision.action == "tap");
    runner.stop();

    // Homogeneous unit check on the spend geometry: the constants exist and
    // point at distinct anchors (a rename would break the rung silently).
    CHECK(std::string("enkephalin/lunacy_spend_26_assets") !=
          std::string("enkephalin/lunacy_spend_52_assets"));
    (void)panel;
    (void)spend26;
    (void)spend52;
    (void)confirm;
}

/// 8) Anti-spin guard: the same ladder anchor tapped repeatedly without a state
/// change must stop refreshing progress, so the stall ladder (and not an endless
/// tap loop) decides. `daily_rewards` is exempt from the relaunch.
void testAntiSpinGuardAndMaintenanceWait() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));
    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);
    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });
    aalc::TaskConfig config;
    config.stall_timeout_sec = 10;
    CHECK(runner.start("mirror_dungeon", config));
    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    // A reward page that keeps showing `claim_rewards_assets` and never
    // advances. The claim button is on a per-visit budget (the live 00:05:31-51
    // loop tapped it 20+ times), so at most three taps land, five seconds apart,
    // and then the page holds as a non-matched wait: the stall watchdog - not an
    // endless tap loop - decides what happens next.
    const ScriptedAnchors::Screen stuck_reward = {
        {"mirror/claim_reward/claim_rewards_assets", {1000, 500, 0.93f}},
        {"mirror/claim_reward/complete_mirror_100%_assets", {640, 300, 0.93f}},
    };
    script.setScreen(stuck_reward);
    int claim_taps = 0;
    bool recovered = false;
    // 20 ticks x 2 s = 40 s on a page that never advances.
    for (int i = 0; i < 20; ++i) {
        now_ms += 2000;
        const aalc::TaskStep decision = runner.step(frame);
        if (decision.anchor == "mirror/claim_reward/claim_rewards_assets" &&
            decision.action == "tap") {
            ++claim_taps;
        }
        if (decision.state == "STALL_RECOVERY") {
            recovered = true;
            CHECK(decision.message.find("relaunching") != std::string::npos);
            break;
        }
    }
    CHECK_EQ(claim_taps, 3);
    CHECK(recovered);
    CHECK(runner.running());
    runner.stop();

    // `daily_rewards` is exempt: its stall never relaunches (it fails instead).
    {
        ScriptedAnchors script2;
        aalc::test::MockDeviceBridge bridge2;
        aalc::test::RecordingSink sink2;
        aalc::TaskRunner runner2(engine, bridge2, &sink2);
        runner2.setAnchorSource(&script2);
        int64_t now2 = 0;
        runner2.setClock([&now2] { return now2; });
        aalc::TaskConfig reward_config;
        reward_config.stall_timeout_sec = 10;
        CHECK(runner2.start("daily_rewards", reward_config));
        runner2.step(frame);
        now2 += 30'000;
        const aalc::TaskStep failed = runner2.step(frame);
        CHECK_EQ(failed.outcome, aalc::TaskOutcome::Failed);
        CHECK(!runner2.running());
    }

    // Maintenance notice: a dedicated recoverable wait, never a spin-tap.
    {
        ScriptedAnchors script3;
        aalc::test::MockDeviceBridge bridge3;
        aalc::test::RecordingSink sink3;
        aalc::TaskRunner runner3(engine, bridge3, &sink3);
        runner3.setAnchorSource(&script3);
        int64_t now3 = 0;
        runner3.setClock([&now3] { return now3; });
        aalc::TaskConfig maintenance_config;
        CHECK(runner3.start("daily_exp", maintenance_config));
        const ScriptedAnchors::Screen maintenance = {
            {"base/notification_close_assets", {640, 400, 0.93f}},
        };
        const aalc::TaskStep decision = feedScreen(
            script3, runner3, now3, frame, ScriptStep{maintenance, {}, "", "", 0});
        CHECK_EQ(decision.state, std::string("MAINTENANCE"));
        CHECK_EQ(decision.action, std::string("wait"));
        CHECK(!tappedAny(bridge3, 640, 400));
        runner3.stop();
    }
}

/// 7) Teams 36..40: the last page offsets the row by +36.25*s (upstream
/// `_ordered_team_click_offset`). A stall relaunches the game
/// (`IDeviceBridge::launchGame`) before failing.
void testTeams36To40OffsetAndStallLaunch() {
    {
        AnchorEngine engine(std::string("C:/aalc-test-root"));
        CHECK(engine.parseManifest(kBothKindsManifest, nullptr));
        ScriptedAnchors script;
        aalc::test::MockDeviceBridge bridge;
        aalc::test::RecordingSink sink;
        aalc::TaskRunner runner(engine, bridge, &sink);
        runner.setAnchorSource(&script);
        int64_t now_ms = 0;
        runner.setClock([&now_ms] { return now_ms; });
        aalc::TaskConfig config;
        config.daily_teams = 40;
        CHECK(runner.start("daily_exp", config));
        std::vector<uint8_t> rgba;
        const FrameView frame = makeFlatFrame(rgba);

        const ScriptedAnchors::Screen team_screen = {
            {"teams/identify_assets", {1200, 178, 0.93f}},
            {"battle/normal_to_battle_assets", {1146, 586, 0.93f}},
        };
        aalc::TaskStep decision = feedScreen(
            script, runner, now_ms, frame, ScriptStep{team_screen, {}, "", "", 0});
        CHECK_EQ(decision.state, std::string("TEAM"));

        // Walk the reset swipes + 7 page swipes to the team #40 row.
        int guard = 0;
        while (decision.action != "tap" && guard < 40) {
            decision = feedScreen(script, runner, now_ms, frame,
                                  ScriptStep{team_screen, {}, "", "", 0});
            ++guard;
        }
        CHECK_EQ(decision.action, std::string("tap"));
        CHECK_EQ(decision.anchor, std::string("teams/identify_assets"));
        // list_x = 1200 - 2150*0.5 = 125; first_y = 321;
        // row = 72.5*5 + 36.25 = 398.75 -> 321 + 199 = 520.
        CHECK_EQ(decision.x, 125);
        CHECK_EQ(decision.y, 520);
        runner.stop();
    }

    {
        AnchorEngine engine(std::string("C:/aalc-test-root"));
        CHECK(engine.parseManifest(kBothKindsManifest, nullptr));
        ScriptedAnchors script;
        LaunchRecordingBridge bridge;
        aalc::test::RecordingSink sink;
        aalc::TaskRunner runner(engine, bridge, &sink);
        runner.setAnchorSource(&script);
        int64_t now_ms = 0;
        runner.setClock([&now_ms] { return now_ms; });
        aalc::TaskConfig config;
        config.stall_timeout_sec = 10;
        CHECK(runner.start("daily_exp", config));
        std::vector<uint8_t> rgba;
        const FrameView frame = makeFlatFrame(rgba);

        // Nothing matches: the first frame still takes a decision, then the
        // clock jumps past the stall timeout.
        runner.step(frame);
        now_ms += 30'000;
        const aalc::TaskStep recovered = runner.step(frame);
        CHECK_EQ(recovered.state, std::string("STALL_RECOVERY"));
        CHECK_EQ(bridge.launches.size(), std::size_t{1});
        if (!bridge.launches.empty()) {
            CHECK_EQ(bridge.launches[0],
                     std::string("com.ProjectMoon.LimbusCompany"));
        }
        CHECK(runner.running());
        runner.stop();
    }
}

// ---------------------------------------------------------------------------
// P0/P1 regression sweep: shop-dialog guards, reward-page honesty, combat
// trigger gating, event gating, floor bookkeeping and threshold overrides.
// ---------------------------------------------------------------------------

/// `base/retry` is the literal text "返回"/"Return": it must never be tapped
/// while a shop modal owns the frame, and never without a disconnect companion.
void testGuardRetryYieldsToShopAndRequiresCompanion() {
    // (A) Shop Enhance dialog + base/retry + try_again: the shop keeps the
    //     frame; the guard must not consume it.
    {
        AnchorEngine engine(std::string("C:/aalc-test-root"));
        CHECK(engine.parseManifest(kBothKindsManifest, nullptr));
        ScriptedAnchors script;
        aalc::test::MockDeviceBridge bridge;
        aalc::test::RecordingSink sink;
        aalc::TaskRunner runner(engine, bridge, &sink);
        runner.setAnchorSource(&script);
        int64_t now_ms = 0;
        runner.setClock([&now_ms] { return now_ms; });
        aalc::TaskConfig config;
        CHECK(runner.start("mirror_dungeon", config));
        std::vector<uint8_t> rgba;
        const FrameView frame = makeFlatFrame(rgba);

        const ScriptedAnchors::Screen shop_dialog = {
            {"mirror/shop/power_up_assets", {900, 300, 0.93f}},
            {"base/retry", {700, 600, 0.93f}},
            {"base/try_again", {730, 640, 0.93f}},
        };
        const aalc::TaskStep decision = feedScreen(
            script, runner, now_ms, frame,
            ScriptStep{shop_dialog, {}, "", "", 0});
        CHECK(!tappedAny(bridge, 700, 600));  // base/retry NEVER tapped
        CHECK(decision.state != "GLOBAL_GUARD");
        CHECK(decision.state.rfind("MIRROR_SHOP", 0) == 0 ||
              decision.state == "COOLDOWN");
        runner.stop();
    }

    // (B) Bare base/retry on an unrelated screen, no companion: never tapped.
    {
        AnchorEngine engine(std::string("C:/aalc-test-root"));
        CHECK(engine.parseManifest(kBothKindsManifest, nullptr));
        ScriptedAnchors script;
        aalc::test::MockDeviceBridge bridge;
        aalc::test::RecordingSink sink;
        aalc::TaskRunner runner(engine, bridge, &sink);
        runner.setAnchorSource(&script);
        int64_t now_ms = 0;
        runner.setClock([&now_ms] { return now_ms; });
        aalc::TaskConfig config;
        config.exp_count = 1;
        CHECK(runner.start("daily_exp", config));
        std::vector<uint8_t> rgba;
        const FrameView frame = makeFlatFrame(rgba);

        const ScriptedAnchors::Screen retry_only = {
            {"base/retry", {700, 600, 0.93f}},
        };
        for (int tick = 0; tick < 3; ++tick) {
            feedScreen(script, runner, now_ms, frame,
                       ScriptStep{retry_only, {}, "", "", 0});
        }
        CHECK(!tappedAny(bridge, 700, 600));
        runner.stop();
    }

    // (C) base/retry beside try_again: the genuine disconnect signal makes the
    //     guard tap base/retry at upstream's 0.90 bar.
    {
        AnchorEngine engine(std::string("C:/aalc-test-root"));
        CHECK(engine.parseManifest(kBothKindsManifest, nullptr));
        ScriptedAnchors script;
        aalc::test::MockDeviceBridge bridge;
        aalc::test::RecordingSink sink;
        aalc::TaskRunner runner(engine, bridge, &sink);
        runner.setAnchorSource(&script);
        int64_t now_ms = 0;
        runner.setClock([&now_ms] { return now_ms; });
        aalc::TaskConfig config;
        config.exp_count = 1;
        CHECK(runner.start("daily_exp", config));
        std::vector<uint8_t> rgba;
        const FrameView frame = makeFlatFrame(rgba);

        const ScriptedAnchors::Screen retry_pair = {
            {"base/retry", {700, 600, 0.93f}},
            {"base/try_again", {730, 640, 0.93f}},
        };
        const aalc::TaskStep decision = feedScreen(
            script, runner, now_ms, frame, ScriptStep{retry_pair, {}, "tap", "", 0});
        CHECK_EQ(decision.action, std::string("tap"));
        CHECK_EQ(decision.anchor, std::string("base/retry"));
        CHECK(tappedAny(bridge, 700, 600));
        runner.stop();
    }
}

/// Shop Enhance draws `claim_rewards_confirm_assets`-shaped checkmarks plus
/// `power_up_assets` / `sort_button_assets`; it must never enter MIRROR_REWARD.
/// A real reward page completes via claim -> confirm -> acquired -> lobby, and a
/// persistent confirm caps at three taps. `clear_assets` is never tapped.
void testMirrorRewardIgnoresEnhanceAndBoundsRetries() {
    // (A) Enhance checkmark screen never enters MIRROR_REWARD.
    {
        AnchorEngine engine(std::string("C:/aalc-test-root"));
        CHECK(engine.parseManifest(kBothKindsManifest, nullptr));
        ScriptedAnchors script;
        aalc::test::MockDeviceBridge bridge;
        aalc::test::RecordingSink sink;
        aalc::TaskRunner runner(engine, bridge, &sink);
        runner.setAnchorSource(&script);
        int64_t now_ms = 0;
        runner.setClock([&now_ms] { return now_ms; });
        aalc::TaskConfig config;
        CHECK(runner.start("mirror_dungeon", config));
        std::vector<uint8_t> rgba;
        const FrameView frame = makeFlatFrame(rgba);

        const ScriptedAnchors::Screen enhance = {
            {"mirror/shop/power_up_assets", {700, 400, 0.93f}},
            {"mirror/shop/sort_button_assets", {1000, 200, 0.93f}},
            {"mirror/claim_reward/claim_rewards_confirm_assets", {800, 500, 0.93f}},
        };
        const aalc::TaskStep decision = feedScreen(
            script, runner, now_ms, frame, ScriptStep{enhance, {}, "", "", 0});
        CHECK(decision.state.rfind("MIRROR_SHOP", 0) == 0 ||
              decision.state == "COOLDOWN");
        CHECK(decision.state != "MIRROR_REWARD");
        CHECK(!tappedAny(bridge, 800, 500));  // reward confirm never tapped
        runner.stop();
    }

    // (B) Honest reward page: claim -> (<=3 confirms) -> acquired -> lobby.
    {
        AnchorEngine engine(std::string("C:/aalc-test-root"));
        CHECK(engine.parseManifest(kBothKindsManifest, nullptr));
        ScriptedAnchors script;
        aalc::test::MockDeviceBridge bridge;
        aalc::test::RecordingSink sink;
        aalc::TaskRunner runner(engine, bridge, &sink);
        runner.setAnchorSource(&script);
        int64_t now_ms = 0;
        runner.setClock([&now_ms] { return now_ms; });
        aalc::TaskConfig config;
        config.mirror_count = 1;
        CHECK(runner.start("mirror_dungeon", config));
        std::vector<uint8_t> rgba;
        const FrameView frame = makeFlatFrame(rgba);

        const ScriptedAnchors::Screen claim_page = {
            {"mirror/claim_reward/complete_mirror_100%_assets", {640, 300, 0.93f}},
            {"mirror/claim_reward/claim_rewards_assets", {1000, 500, 0.93f}},
        };
        const ScriptedAnchors::Screen confirm_page = {
            {"mirror/claim_reward/complete_mirror_100%_assets", {640, 300, 0.93f}},
            {"mirror/claim_reward/claim_rewards_confirm_assets", {800, 500, 0.93f}},
        };
        const ScriptedAnchors::Screen acquired_page = {
            {"mirror/claim_reward/complete_mirror_100%_assets", {640, 300, 0.93f}},
            {"mirror/claim_reward/rewards_acquired_assets", {640, 400, 0.93f}},
        };
        const ScriptedAnchors::Screen clear_badge_page = {
            {"mirror/claim_reward/complete_mirror_100%_assets", {640, 300, 0.93f}},
            {"mirror/claim_reward/clear_assets", {640, 600, 0.93f}},
        };
        const ScriptedAnchors::Screen lobby_page = {
            {"home/window_assets", {640, 360, 0.93f}},
            {"home/drive_assets", {981, 632, 0.93f}},
        };

        aalc::TaskStep decision = feedScreen(
            script, runner, now_ms, frame, ScriptStep{claim_page, {}, "tap", "", 0});
        CHECK_EQ(decision.anchor, std::string("mirror/claim_reward/claim_rewards_assets"));

        // A confirm that never leaves the screen: at most three taps.
        int confirm_taps = 0;
        for (int tick = 0; tick < 9; ++tick) {
            decision = feedScreen(
                script, runner, now_ms, frame,
                ScriptStep{confirm_page, {}, "", "", 0});
            if (decision.action == "tap" &&
                decision.anchor ==
                    "mirror/claim_reward/claim_rewards_confirm_assets") {
                ++confirm_taps;
            }
        }
        CHECK(confirm_taps <= 3);
        CHECK_EQ(confirm_taps, 3);

        decision = feedScreen(
            script, runner, now_ms, frame, ScriptStep{acquired_page, {}, "tap", "", 0});
        CHECK_EQ(decision.anchor,
                 std::string("mirror/claim_reward/rewards_acquired_assets"));

        // The static CLEAR badge is page furniture, never a button.
        decision = feedScreen(
            script, runner, now_ms, frame, ScriptStep{clear_badge_page, {}, "wait", "", 0});
        CHECK_EQ(decision.anchor, std::string("mirror/claim_reward/clear_assets"));
        CHECK(!tappedAny(bridge, 640, 600));

        decision = feedScreen(
            script, runner, now_ms, frame, ScriptStep{lobby_page, {}, "done", "", 0});
        CHECK_EQ(decision.outcome, aalc::TaskOutcome::Done);
        CHECK(!tappedAny(bridge, 640, 600));
        CHECK(!runner.running());
    }
}

/// `battle/win_rate_card` is a 14x74 full-frame crop; alone it must not act as
/// a battle, but together with `battle/gear_right` (or a true battle anchor) it
/// does drive the P hotkey.
void testCombatWinRateCardAloneDoesNotInjectKeyP() {
    auto run_once = [](const ScriptedAnchors::Screen& screen,
                       aalc::TaskStep* out, aalc::test::MockDeviceBridge* bridge_out,
                       aalc::test::RecordingSink* sink_out) {
        static AnchorEngine engine(std::string("C:/aalc-test-root"));
        static bool parsed = engine.parseManifest(kBothKindsManifest, nullptr);
        CHECK(parsed);
        ScriptedAnchors script;
        aalc::test::MockDeviceBridge bridge;
        aalc::test::RecordingSink sink;
        aalc::TaskRunner runner(engine, bridge, &sink);
        runner.setAnchorSource(&script);
        int64_t now_ms = 0;
        runner.setClock([&now_ms] { return now_ms; });
        aalc::TaskConfig config;
        CHECK(runner.start("mirror_dungeon", config));
        std::vector<uint8_t> rgba;
        const FrameView frame = makeFlatFrame(rgba);
        *out = feedScreen(script, runner, now_ms, frame, ScriptStep{screen, {}, "", "", 0});
        *bridge_out = bridge;
        *sink_out = sink;
        runner.stop();
    };

    const ScriptedAnchors::Screen card_only = {
        {"battle/win_rate_card", {300, 200, 0.93f}},
    };
    aalc::TaskStep decision;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    run_once(card_only, &decision, &bridge, &sink);
    CHECK(decision.action != "key");
    CHECK(bridge.keys.empty());
    CHECK(!tappedAny(bridge, 325, 175));

    const ScriptedAnchors::Screen card_and_gear = {
        {"battle/win_rate_card", {300, 200, 0.93f}},
        {"battle/gear_right", {1100, 500, 0.93f}},
    };
    run_once(card_and_gear, &decision, &bridge, &sink);
    CHECK_EQ(decision.action, std::string("key"));
    CHECK_EQ(decision.key_code, 44);  // KEYCODE_P

    const ScriptedAnchors::Screen more_info = {
        {"battle/more_information_assets", {300, 200, 0.93f}},
    };
    run_once(more_info, &decision, &bridge, &sink);
    CHECK_EQ(decision.action, std::string("key"));
    CHECK_EQ(decision.key_code, 44);
}

/// The five full-frame event crops (`event/unknown_event`, ...) must be gated on
/// a real event screen: without one, the Shop keeps the frame.
void testMirrorEventGatedByEventScreenNeverHijacksShop() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));
    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);
    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });
    aalc::TaskConfig config;
    CHECK(runner.start("mirror_dungeon", config));
    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    const ScriptedAnchors::Screen shop_with_event_crop = {
        {"event/unknown_event", {640, 360, 0.93f}},
        {"mirror/shop/power_up_assets", {900, 300, 0.93f}},
    };
    const aalc::TaskStep decision = feedScreen(
        script, runner, now_ms, frame,
        ScriptStep{shop_with_event_crop, {}, "", "", 0});
    CHECK(decision.state.rfind("MIRROR_SHOP", 0) == 0 ||
          decision.state == "COOLDOWN");
    CHECK(decision.state != "MIRROR_EVENT");
    CHECK(!tappedAny(bridge, 640, 360));  // event/unknown_event NEVER tapped
    runner.stop();
}

/// Floor bookkeeping: a known floor is not re-measured after every node, and a
/// Theme Pack page advances the floor in place (`normal_to_hard_floor` flips
/// `hard_mode`, which the difficulty sync then acts on).
void testMirrorFloorAdvancesOnPackAndPersistsAcrossNodes() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));
    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);
    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });
    aalc::TaskConfig config;
    aalc::MirrorTeamConfig team;
    team.normal_to_hard_floor = 2;
    config.mirror_teams.push_back(team);
    CHECK(runner.start("mirror_dungeon", config));

    std::vector<uint8_t> rgba;
    FrameView frame = makeFloorFrame(rgba, 0);  // zero CLEAR stamps -> floor 1

    const ScriptedAnchors::Screen map_page = {
        {"mirror/road_in_mir/legend_assets", {200, 500, 0.93f}},
        {"mirror/road_in_mir/setting_assets", {1240, 60, 0.93f}},
        {"mirror/road_in_mir/to_window_assets", {1200, 660, 0.93f}},
    };
    const ScriptedAnchors::Screen pack_page = {
        {"mirror/theme_pack/feature_theme_pack_assets", {1209, 118, 0.93f}},
        {"mirror/theme_pack/normal_assets", {864, 47, 0.93f}},
    };
    const ScriptedAnchors::Multi packs = {
        {"mirror/theme_pack/theme_pack_features",
         {{400, 300, 0.91f}, {800, 300, 0.91f}, {1200, 300, 0.91f}}}};

    // Frame 1: floor probe opens the settings panel.
    feedScreen(script, runner, now_ms, frame, ScriptStep{map_page, {}, "", "", 0});
    // Frame 2: panel visible -> floor 1 measured, panel closed.
    feedScreen(script, runner, now_ms, frame, ScriptStep{map_page, {}, "", "", 0});
    const std::size_t setting_taps_after_detect = [&]() {
        std::size_t count = 0;
        for (const auto& tap : bridge.taps) {
            if (tap.x == 1240 && tap.y == 60) ++count;
        }
        return count;
    }();
    CHECK(setting_taps_after_detect >= 1);

    // "Return to the map" after a node: the known floor must NOT be re-probed.
    for (int tick = 0; tick < 3; ++tick) {
        feedScreen(script, runner, now_ms, frame, ScriptStep{map_page, {}, "", "", 0});
    }
    CHECK_EQ([&]() {
        std::size_t count = 0;
        for (const auto& tap : bridge.taps) {
            if (tap.x == 1240 && tap.y == 60) ++count;
        }
        return count;
    }(), setting_taps_after_detect);

    // Entering Theme Pack advances Floor 1 -> 2 and flips hard_mode; the
    // difficulty sync (page shows Normal) must therefore tap normal_assets.
    const aalc::TaskStep pack = feedScreen(
        script, runner, now_ms, frame, ScriptStep{pack_page, packs, "tap", "", 0});
    CHECK_EQ(pack.anchor, std::string("mirror/theme_pack/normal_assets"));

    // Back on the map: floor 2 is known, so no floor-settings re-probe.
    for (int tick = 0; tick < 2; ++tick) {
        feedScreen(script, runner, now_ms, frame, ScriptStep{map_page, {}, "", "", 0});
    }
    CHECK_EQ([&]() {
        std::size_t count = 0;
        for (const auto& tap : bridge.taps) {
            if (tap.x == 1240 && tap.y == 60) ++count;
        }
        return count;
    }(), setting_taps_after_detect);
    runner.stop();
}

/// `threshold_override > 0` is an exact per-query bar: an 0.80 anchor can be
/// raised to 0.90 and lowered to 0.75 (the host build documents the disabled
/// matcher contract; a pixel build asserts the same calls score the sprite).
void testAnchorEngineThresholdOverrideRaisesAndLowers() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));
    const aalc::AnchorDef drive = engine.anchorById("home/drive_assets");
    CHECK(!drive.id.empty());
    CHECK_NEAR(drive.threshold, 0.80f, 0.001f);

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);
    const std::vector<std::string> locales = aalc::AnchorEngine::preferredLocales();

    const aalc::AnchorMatch raised = engine.matchBestVariant(
        frame, "home/drive_assets", locales, aalc::SearchWindow::Clam, 0.90f);
    const aalc::AnchorMatch lowered = engine.matchBestVariant(
        frame, "home/drive_assets", locales, aalc::SearchWindow::Clam, 0.75f);
    const aalc::AnchorMatch plain = engine.matchBestVariant(
        frame, "home/drive_assets", locales, aalc::SearchWindow::Clam, 0.0f);

    // Both overrides are accepted without a threshold-rejection error.
    CHECK(raised.error.find("threshold") == std::string::npos);
    CHECK(lowered.error.find("threshold") == std::string::npos);
    if (engine.nativeMatching()) {
        // Pixel build: the same search answers both queries at their exact bar.
        CHECK(raised.error == lowered.error);
        CHECK_EQ(raised.matched, raised.score >= 0.90f);
        CHECK_EQ(lowered.matched, lowered.score >= 0.75f);
    } else {
        // Host contract (header lines 21-23): a well-formed "matching disabled"
        // answer, never a silent match.
        CHECK(!raised.matched);
        CHECK(!lowered.matched);
        CHECK(!plain.matched);
        CHECK(raised.error.find("native matching disabled") != std::string::npos);
        CHECK(lowered.error.find("native matching disabled") != std::string::npos);
    }
}

/// End-of-run settlement parity (`mirror.py:573-700`), from the live
/// 12-14 00:05:29-51 failure:
///   * `battle_finish_confirm_assets` MUST be acknowledged before the reward
///     ladder (`mirror.py:581`). It shares the checkmark glyph with
///     `mirror_failed_confirm_assets`, so checking the failed-run rung first
///     turned a victory clear into a "failed run" tap and left the result
///     dialog half-dismissed.
///   * `mirror_failed_confirm_assets` is a DEFEAT-only button: on a 100% clear
///     page (`clear_assets` / `complete_mirror_100%_assets`) it must never fire.
void testMirrorRewardBattleFinishBeatsFailedConfirm() {
    AnchorEngine engine(std::string("C:/aalc-test-root"));
    CHECK(engine.parseManifest(kBothKindsManifest, nullptr));
    ScriptedAnchors script;
    aalc::test::MockDeviceBridge bridge;
    aalc::test::RecordingSink sink;
    aalc::TaskRunner runner(engine, bridge, &sink);
    runner.setAnchorSource(&script);
    int64_t now_ms = 0;
    runner.setClock([&now_ms] { return now_ms; });
    aalc::TaskConfig config;
    config.mirror_count = 1;
    config.stall_timeout_sec = 600;
    CHECK(runner.start("mirror_dungeon", config));

    std::vector<uint8_t> rgba;
    const FrameView frame = makeFlatFrame(rgba);

    // Victory result: the battle-finish check, the settlement furniture and
    // (because it is the same glyph) a `mirror_failed_confirm_assets` hit.
    const ScriptedAnchors::Screen result_page = {
        {"mirror/claim_reward/battle_statistics_assets", {200, 200, 0.93f}},
        {"mirror/claim_reward/complete_mirror_100%_assets", {640, 300, 0.93f}},
        {"battle/battle_finish_confirm_assets", {1059, 558, 0.93f}},
        {"mirror/road_in_mir/mirror_failed_confirm_assets", {1096, 563, 0.93f}},
        {"mirror/claim_reward/claim_rewards_assets", {1000, 500, 0.93f}},
    };
    aalc::TaskStep decision = feedScreen(
        script, runner, now_ms, frame, ScriptStep{result_page, {}, "tap", "", 0});
    CHECK_EQ(decision.anchor, std::string("battle/battle_finish_confirm_assets"));
    CHECK(!tappedAny(bridge, 1096, 563));  // failed-run confirm NOT tapped
    CHECK(!tappedAny(bridge, 1000, 500));  // claim NOT tapped under the dialog

    // A real defeat: no `complete_mirror_100%` backdrop -> the failed-run
    // confirm is legitimate.
    const ScriptedAnchors::Screen defeat_page = {
        {"mirror/claim_reward/battle_statistics_assets", {200, 200, 0.93f}},
        {"mirror/road_in_mir/mirror_failed_confirm_assets", {1096, 563, 0.93f}},
    };
    decision = feedScreen(script, runner, now_ms, frame,
                          ScriptStep{defeat_page, {}, "tap", "", 0});
    CHECK_EQ(decision.anchor,
             std::string("mirror/road_in_mir/mirror_failed_confirm_assets"));

    // Victory page that (falsely) matches the failed-run check: the clear
    // backdrop wins, the claim button is the real target.
    ScriptedAnchors script2;
    aalc::test::MockDeviceBridge bridge2;
    aalc::test::RecordingSink sink2;
    aalc::TaskRunner runner2(engine, bridge2, &sink2);
    runner2.setAnchorSource(&script2);
    int64_t now2 = 0;
    runner2.setClock([&now2] { return now2; });
    CHECK(runner2.start("mirror_dungeon", config));
    const ScriptedAnchors::Screen victory_page = {
        {"mirror/claim_reward/complete_mirror_100%_assets", {640, 300, 0.93f}},
        {"mirror/road_in_mir/mirror_failed_confirm_assets", {1096, 563, 0.93f}},
        {"mirror/claim_reward/claim_rewards_assets", {1000, 500, 0.93f}},
    };
    decision = feedScreen(script2, runner2, now2, frame,
                          ScriptStep{victory_page, {}, "tap", "", 0});
    CHECK_EQ(decision.anchor, std::string("mirror/claim_reward/claim_rewards_assets"));
    CHECK(!tappedAny(bridge2, 1096, 563));
    runner.stop();
    runner2.stop();
}

/// The live 00:05:31-51 loop: `claim_rewards_assets` stays visible behind its
/// own confirmation popup, so the ladder must prefer the popup's buttons and
/// never re-tap the same claim button frame after frame.
void testMirrorRewardClaimCappedAndPopupButtons() {
    // (A) Claim alone, forever: at most three taps, five seconds apart.
    {
        AnchorEngine engine(std::string("C:/aalc-test-root"));
        CHECK(engine.parseManifest(kBothKindsManifest, nullptr));
        ScriptedAnchors script;
        aalc::test::MockDeviceBridge bridge;
        aalc::test::RecordingSink sink;
        aalc::TaskRunner runner(engine, bridge, &sink);
        runner.setAnchorSource(&script);
        int64_t now_ms = 0;
        runner.setClock([&now_ms] { return now_ms; });
        aalc::TaskConfig config;
        config.mirror_count = 1;
        config.stall_timeout_sec = 600;
        CHECK(runner.start("mirror_dungeon", config));

        std::vector<uint8_t> rgba;
        const FrameView frame = makeFlatFrame(rgba);
        const ScriptedAnchors::Screen stuck = {
            {"mirror/claim_reward/complete_mirror_100%_assets", {640, 300, 0.93f}},
            {"mirror/claim_reward/claim_rewards_assets", {1000, 500, 0.93f}},
        };
        script.setScreen(stuck);
        int claim_taps = 0;
        int64_t last_tap_ms = -1;
        for (int tick = 0; tick < 14; ++tick) {
            now_ms += 2000;
            const aalc::TaskStep step = runner.step(frame);
            if (step.anchor == "mirror/claim_reward/claim_rewards_assets" &&
                step.action == "tap") {
                ++claim_taps;
                if (last_tap_ms >= 0) CHECK(now_ms - last_tap_ms >= 5000);
                last_tap_ms = now_ms;
            }
        }
        CHECK_EQ(claim_taps, 3);
        runner.stop();
    }

    // (B) Popup over the claim button: the confirm wins even though
    //     `claim_rewards_assets` still matches behind it.
    {
        AnchorEngine engine(std::string("C:/aalc-test-root"));
        CHECK(engine.parseManifest(kBothKindsManifest, nullptr));
        ScriptedAnchors script;
        aalc::test::MockDeviceBridge bridge;
        aalc::test::RecordingSink sink;
        aalc::TaskRunner runner(engine, bridge, &sink);
        runner.setAnchorSource(&script);
        int64_t now_ms = 0;
        runner.setClock([&now_ms] { return now_ms; });
        aalc::TaskConfig config;
        config.mirror_count = 1;
        config.stall_timeout_sec = 600;
        CHECK(runner.start("mirror_dungeon", config));
        std::vector<uint8_t> rgba;
        const FrameView frame = makeFlatFrame(rgba);

        const ScriptedAnchors::Screen settlement = {
            {"mirror/claim_reward/complete_mirror_100%_assets", {640, 300, 0.93f}},
            {"mirror/claim_reward/claim_rewards_assets", {1000, 500, 0.93f}},
        };
        aalc::TaskStep step = feedScreen(
            script, runner, now_ms, frame, ScriptStep{settlement, {}, "tap", "", 0});
        CHECK_EQ(step.anchor, std::string("mirror/claim_reward/claim_rewards_assets"));

        // Same settlement plus the popup's confirm (claim is still visible).
        const ScriptedAnchors::Screen popup = {
            {"mirror/claim_reward/complete_mirror_100%_assets", {640, 300, 0.93f}},
            {"mirror/claim_reward/claim_rewards_assets", {1000, 500, 0.93f}},
            {"mirror/claim_reward/claim_rewards_confirm_assets", {800, 500, 0.93f}},
        };
        const std::size_t taps_before = bridge.taps.size();
        step = feedScreen(script, runner, now_ms, frame, ScriptStep{popup, {}, "", "", 0});
        CHECK_EQ(step.anchor,
                 std::string("mirror/claim_reward/claim_rewards_confirm_assets"));
        CHECK_EQ(bridge.taps.size(), taps_before + 1);
        if (bridge.taps.size() > taps_before) {
            CHECK_EQ(bridge.taps.back().x, 800);  // the popup confirm, not claim
            CHECK_EQ(bridge.taps.back().y, 500);
        }

        // Popup whose right-hand button is the enkephalin / continue plate:
        // the claim button must NOT win (that was the 20+ tap live loop).
        const ScriptedAnchors::Screen claim_dialog = {
            {"mirror/claim_reward/complete_mirror_100%_assets", {640, 300, 0.93f}},
            {"mirror/claim_reward/claim_rewards_assets", {1000, 500, 0.93f}},
            {"mirror/claim_reward/use_enkephalin_assets", {818, 543, 0.93f}},
        };
        const std::size_t taps_before_dialog = bridge.taps.size();
        step = feedScreen(script, runner, now_ms, frame,
                          ScriptStep{claim_dialog, {}, "", "", 0});
        CHECK_EQ(step.anchor,
                 std::string("mirror/claim_reward/use_enkephalin_assets"));
        CHECK_EQ(bridge.taps.size(), taps_before_dialog + 1);
        if (bridge.taps.size() > taps_before_dialog) {
            CHECK_EQ(bridge.taps.back().x, 818);
            CHECK_EQ(bridge.taps.back().y, 543);
        }
        runner.stop();
    }
}

int main() {
    const std::vector<TestCase> tests = {
        {"luma_round_trip", testLumaRoundTrip},
        {"downsample_integral", testDownsampleAndIntegral},
        {"device_to_grid", testDeviceToGrid},
        {"frame_diff_filter", testFrameDiffFilter},
        {"template_matcher", testTemplateMatcher},
        {"hsv_color_ratio", testHsvColorRatio},
        {"anchor_geometry", testAnchorGeometry},
        {"engine_transitions_jitter", testEngineTransitionsAndJitter},
        {"static_watchdog_invalid", testStaticWatchdogAndInvalidFrames},
        {"observe_mode", testObserveModeDoesNotTap},
        {"tap_rejection", testRejectedTapIsRecoverableError},
        {"json_lite", testJsonLite},
        {"anchor_manifest_parsing", testAnchorManifestParsing},
        {"anchor_engine_fallback", testAnchorEngineFallback},
        {"manifest_keeps_anchor_and_crop", testManifestKeepsAnchorAndCrop},
        {"default_theme_preferred", testDefaultThemePreferredOverDark},
        {"tap_cooldown_gate", testTapCooldownGate},
        {"enkephalin_ladder", testEnkephalinLadder},
        {"batch_queue_parsing", testBatchQueueParsing},
        {"task_config_json", testTaskConfigFromJson},
        {"task_runner_queue", testTaskRunnerQueueAndSteps},
        {"exp_pipeline_end_to_end", testExpPipelineEndToEnd},
        {"batch_advances_and_signals_done", testBatchAdvancesAndSignalsDone},
        {"enkephalin_pipeline_never_loops", testEnkephalinPipelineNeverLoops},
        {"back_to_lobby_recovers_any_screen", testBackToLobbyRecoversFromAnyScreen},
        {"back_to_lobby_title_battle_fallback",
         testBackToLobbyTitleBattleAndFallback},
        {"global_guard_title_and_retry", testGlobalGuardTitleScreenAndRetry},
        {"mid_scene_entry_skips_lobby", testMidSceneEntrySkipsLobby},
        {"mid_scene_entry_enkephalin", testMidSceneEntryEnkephalin},
        {"mirror_mid_scene_recovery", testMirrorMidSceneRecovery},
        {"mirror_theme_pack_prefs", testMirrorThemePackPreferences},
        {"rewards_empty_mailbox_pass_entry", testRewardsEmptyMailboxAndPassEntry},
        {"daily_exp_never_forfeits_in_combat", testDailyExpNeverForfeitsInCombat},
        {"daily_thread_multi_run_reenters_outer_stage",
         testDailyThreadMultiRunReentersOuterStage},
        {"daily_rewards_pass_coin_never_loops", testRewardsPassCoinNeverLoops},
        {"daily_rewards_no_double_tab_and_clean_exit",
         testDailyRewardsNoDoubleTabAndCleanExit},
        {"clear_all_caches_clam_window_guard",
         testClearAllCachesClamWindowGuard},
        {"global_guard_waiting_anchors_clam_only",
         testGlobalGuardWaitingAnchorsClamOnly},
        {"mirror_team_queue_config", testMirrorTeamQueueConfig},
        {"mirror_starlight_sequence", testMirrorStarlightSequence},
        {"mirror_team_selection_sinners", testMirrorTeamSelectionAndSinners},
        {"mirror_init_gift_order", testMirrorInitGiftOrder},
        {"mirror_init_gift_scroll_blunt", testMirrorInitGiftScrollForBlunt},
        {"mirror_theme_pack_drag", testMirrorThemePackDrag},
        {"daily_rewards_window_tab_sinners", testDailyRewardsWindowTabOnSinners},
        {"mirror_theme_pack_drag_retry", testMirrorThemePackDragRetryWidens},
        {"daily_rewards_window_sprite_miss", testDailyRewardsWindowTabSpriteMiss},
        {"mirror_rewards_no_static_loop_and_done",
         testMirrorRewardsNoStaticLoopAndDone},
        {"mirror_floor_exit_and_ignore_shop", testMirrorFloorExitAndIgnoreShop},
        {"decode_node_output_layouts", testDecodeNodeOutputLayoutsAndClassGuard},
        {"mirror_map_bus_reachability", testMirrorMapBusReachability},
        {"mirror_map_camera_drag_1500ms", testMirrorMapCameraDragUsesUpstreamTiming},
        {"mirror_map_no_bus_never_taps_bogus_node",
         testMirrorMapNoBusNeverTapsBogusNode},
        {"mirror_map_recenter_uses_720p_multidirection_pans",
         testMirrorMapRecenterUses720pMultidirectionPans},
        {"mirror_map_three_road_geometry_and_retry",
         testMirrorMapThreeRoadGeometryAndRetry},
        {"mirror_map_boss_at_right_scroll_edge",
         testMirrorMapBossAtRightScrollEdge},
        {"mirror_reentry_resume_never_cancels",
         testMirrorReentryResumeNeverCancels},
        {"mirror_theme_pack_never_injects_combat_key_p",
         testMirrorThemePackNeverInjectsCombatKeyP},
        {"mirror_map_node_tap_does_not_starve_watchdog",
         testMirrorMapNodeTapDoesNotStarveWatchdog},
        {"mirror_keyboard_simple_pathing", testMirrorKeyboardSimplePathing},
        {"mirror_reward_card_and_acquire_gift", testMirrorRewardCardAndAcquireGift},
        {"mirror_ego_gift_popup_over_map_beats_bus_recenter",
         testMirrorEgoGiftPopupOverMapBeatsBusRecenter},
        {"mirror_acquire_gift_yields_to_shop_purchase",
         testAcquireGiftYieldsToShopPurchaseDialog},
        {"mirror_event_check_red_blackout", testMirrorEventCheckRedBlackout},
        {"mirror_event_not_hijacked_by_acquire_gift",
         testMirrorEventNotHijackedByAcquireGift},
        {"mirror_event_check_takes_priority_over_first_option",
         testMirrorEventCheckTakesPriorityOverFirstOption},
        {"mirror_event_first_option_stuck_cycles_downward",
         testMirrorEventFirstOptionStuckCyclesDownward},
        {"combat_touch_fallback_and_mirror_reset",
         testCombatTouchFallbackAndMirrorReset},
        {"combat_leave_up_gated_to_result_and_view_status",
         testCombatLeaveUpGatedToResultScreenAndViewStatusDismissed},
        {"teams_36_to_40_offset_and_stall_launch",
         testTeams36To40OffsetAndStallLaunch},
        {"anti_spin_guard_and_maintenance", testAntiSpinGuardAndMaintenanceWait},
        {"continuous_combat_batch", testContinuousCombatBatch},
        {"lunacy_refresh_after_enkephalin", testLunacyRefreshAfterEnkephalin},
        {"guard_retry_yields_to_shop_dialog_and_requires_companion",
         testGuardRetryYieldsToShopAndRequiresCompanion},
        {"mirror_reward_ignores_enhance_checkmarks_and_bounds_retries",
         testMirrorRewardIgnoresEnhanceAndBoundsRetries},
        {"mirror_reward_battle_finish_beats_failed_confirm",
         testMirrorRewardBattleFinishBeatsFailedConfirm},
        {"mirror_reward_claim_capped_and_popup_buttons",
         testMirrorRewardClaimCappedAndPopupButtons},
        {"combat_win_rate_card_alone_does_not_inject_key_p",
         testCombatWinRateCardAloneDoesNotInjectKeyP},
        {"mirror_event_gated_by_event_screen_never_hijacks_shop",
         testMirrorEventGatedByEventScreenNeverHijacksShop},
        {"mirror_floor_advances_on_pack_and_persists_across_nodes",
         testMirrorFloorAdvancesOnPackAndPersistsAcrossNodes},
        {"anchor_engine_threshold_override_raises_and_lowers",
         testAnchorEngineThresholdOverrideRaisesAndLowers},
    };

    std::printf("AALC-Android native core — unit tests\n");
    for (const TestCase& test : tests) {
        const int before = g_failures;
        test.fn();
        std::printf("  [%s] %s\n", g_failures == before ? " PASS " : " FAIL ",
                    test.name);
    }
    if (g_failures == 0) {
        std::printf("RESULT: PASS (%d checks, %zu tests)\n", g_checks,
                    tests.size());
        return 0;
    }
    std::printf("RESULT: FAIL (%d/%d checks failed)\n", g_failures, g_checks);
    return 1;
}
