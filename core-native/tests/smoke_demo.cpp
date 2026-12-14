// AALC-Android — host runnable smoke demo + per-frame benchmark.
//
//   ./aalc_smoke_demo            (Release build recommended)
//
// Part 1 drives the real SmokeEngine through the whole MVP state machine with
// synthetic 1280x720 RGBA frames and asserts every transition, every tap target
// and every jitter bound.
//
// Part 2 benchmarks 20 iterations of "1280x720 frame diff + two ROI template
// matches" and asserts the average is comfortably under the RFC-001 30 ms
// per-frame red line.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "synthetic_scene.hpp"

namespace {

using aalc::AnchorSpec;
using aalc::CoreState;
using aalc::EngineConfig;
using aalc::ErrorCode;
using aalc::FrameView;
using aalc::FrameDiffFilter;
using aalc::LumaFrame;
using aalc::TapRecord;
using aalc::TemplateMatcher;
using aalc::test::MockDeviceBridge;
using aalc::test::RecordingSink;
using aalc::test::SceneBuilder;

int g_failures = 0;

#define REQUIRE(cond)                                                        \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "  FAIL %s:%d  %s\n", __FILE__, __LINE__,   \
                         #cond);                                             \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

#define REQUIRE_NEAR(actual, expected, tolerance)                            \
    do {                                                                     \
        if (std::fabs((actual) - (expected)) > (tolerance)) {                \
            std::fprintf(stderr,                                             \
                         "  FAIL %s:%d  %s=%.3f expected %.3f +- %.3f\n",    \
                         __FILE__, __LINE__, #actual,                        \
                         static_cast<double>(actual),                         \
                         static_cast<double>(expected),                       \
                         static_cast<double>(tolerance));                     \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

const AnchorSpec* anchorByName(const std::vector<AnchorSpec>& anchors,
                               const std::string& name) {
    for (const auto& anchor : anchors) {
        if (anchor.name == name) return &anchor;
    }
    return nullptr;
}

SceneBuilder makeScene(const std::vector<AnchorSpec>& anchors,
                       const std::vector<std::string>& names, int serial) {
    SceneBuilder scene;
    scene.drawHud(serial);
    for (const auto& name : names) {
        const AnchorSpec* anchor = anchorByName(anchors, name);
        if (anchor == nullptr) {
            std::fprintf(stderr, "  FAIL unknown anchor %s\n", name.c_str());
            ++g_failures;
            continue;
        }
        scene.drawAnchor(*anchor);
    }
    return scene;
}

std::string stateList(const RecordingSink& sink) {
    std::string out;
    for (const auto& event : sink.states) {
        if (!out.empty()) out += " -> ";
        out += aalc::stateName(event.state);
    }
    return out;
}

void printTapReport(const MockDeviceBridge& bridge,
                    const std::vector<AnchorSpec>& anchors) {
    std::printf("  taps (%zu):\n", bridge.taps.size());
    for (const auto& tap : bridge.taps) {
        std::printf("    (%4d,%4d) %dms\n", tap.x, tap.y, tap.duration_ms);
    }
    (void)anchors;
}

// ---------------------------------------------------------------------------
// Part 1: full vertical slice walk-through
// ---------------------------------------------------------------------------
void runStateMachineWalkthrough(const std::vector<AnchorSpec>& anchors) {
    std::printf("== Part 1: state machine walkthrough (1280x720 synthetic) ==\n");

    MockDeviceBridge bridge;
    RecordingSink sink;

    EngineConfig config;
    config.seed = 0x5EED1234ULL;
    config.max_static_frames = 60;  // the demo pushes only 12 static frames
    config.bridge_timeout_ms = 8000;

    aalc::SmokeEngine engine(bridge, sink, config, anchors);
    REQUIRE(bridge.capture_calls == 0);

    REQUIRE(engine.start("push"));
    REQUIRE(engine.running());
    REQUIRE(engine.state() == CoreState::CheckGuard);
    REQUIRE(engine.cadenceMs() == 300);

    // --- a) static lobby: 1 processed frame, the rest skipped ----------------
    const SceneBuilder lobby = makeScene(anchors, {}, 0);
    const FrameView lobby_view = lobby.view(0);
    for (int i = 0; i < 12; ++i) {
        REQUIRE(engine.pushFrame(lobby_view));
    }
    aalc::Telemetry tel = engine.telemetry();
    REQUIRE(tel.frames_pushed == 12);
    REQUIRE(tel.frames_skipped_static >= 11);  // first frame is always "changed"
    REQUIRE(tel.frames_processed == 1);
    REQUIRE(bridge.taps.empty());
    REQUIRE(engine.state() == CoreState::CheckGuard);

    // --- b) guard toggle appears --------------------------------------------
    const SceneBuilder guard = makeScene(anchors, {"guard"}, 100);
    REQUIRE(engine.pushFrame(guard.view(100)));
    REQUIRE(engine.state() == CoreState::CombatWinrate);
    REQUIRE(sink.states.size() == 2);
    REQUIRE(sink.states[1].state == CoreState::CombatWinrate);
    REQUIRE(engine.cadenceMs() == 300);

    // --- c) winrate panel: first combat frame -------------------------------
    const SceneBuilder combat = makeScene(anchors, {"winrate", "start"}, 200);
    REQUIRE(engine.pushFrame(combat.view(200)));
    REQUIRE(engine.state() == CoreState::CombatStart);
    REQUIRE(bridge.taps.size() == 1);
    REQUIRE(bridge.taps[0].duration_ms == 60);

    // --- d) next redraw: the start arrow is tapped --------------------------
    const SceneBuilder combat2 = makeScene(anchors, {"winrate", "start"}, 201);
    REQUIRE(engine.pushFrame(combat2.view(201)));
    REQUIRE(engine.state() == CoreState::WaitResult);
    REQUIRE(engine.cadenceMs() == 1200);  // combat wait cadence
    REQUIRE(bridge.taps.size() == 2);

    // --- e) result banner ---------------------------------------------------
    const SceneBuilder result = makeScene(anchors, {"result"}, 300);
    REQUIRE(engine.pushFrame(result.view(300)));
    REQUIRE(engine.state() == CoreState::CombatWinrate);
    REQUIRE(engine.cadenceMs() == 300);
    REQUIRE(bridge.taps.size() == 3);
    REQUIRE(engine.telemetry().rounds_completed == 1);

    // --- f) second round ----------------------------------------------------
    REQUIRE(engine.pushFrame(combat.view(400)));
    REQUIRE(engine.state() == CoreState::CombatStart);
    REQUIRE(engine.pushFrame(combat2.view(401)));
    REQUIRE(engine.state() == CoreState::WaitResult);
    REQUIRE(bridge.taps.size() == 5);

    // --- g) disconnect banner -------------------------------------------------
    const SceneBuilder disconnect =
        makeScene(anchors, {"disconnect_banner"}, 500);
    REQUIRE(engine.pushFrame(disconnect.view(500)));
    REQUIRE(engine.state() == CoreState::ReconnectRecovery);
    REQUIRE(!sink.errors.empty());
    REQUIRE(sink.errors.back().recoverable);

    // --- h) reconnect button --------------------------------------------------
    const SceneBuilder reconnect =
        makeScene(anchors, {"reconnect_button"}, 600);
    REQUIRE(engine.pushFrame(reconnect.view(600)));
    REQUIRE(engine.state() == CoreState::CheckGuard);
    REQUIRE(bridge.taps.size() == 6);

    // --- i) stop --------------------------------------------------------------
    engine.stop();
    REQUIRE(!engine.running());
    REQUIRE(engine.state() == CoreState::Idle);

    // --- assertions ----------------------------------------------------------
    std::printf("  transitions: %s\n", stateList(sink).c_str());
    const std::vector<CoreState> expected = {
        CoreState::CheckGuard,
        CoreState::CombatWinrate,
        CoreState::CombatStart,
        CoreState::WaitResult,
        CoreState::CombatWinrate,
        CoreState::CombatStart,
        CoreState::WaitResult,
        CoreState::ReconnectRecovery,
        CoreState::CheckGuard,
        CoreState::Idle,
    };
    REQUIRE(sink.states.size() == expected.size());
    for (std::size_t i = 0; i < expected.size() && i < sink.states.size(); ++i) {
        REQUIRE(sink.states[i].state == expected[i]);
    }

    const std::vector<TapRecord> tap_log = engine.tapLog();
    const std::vector<std::string> expected_taps = {
        "winrate", "start", "result", "winrate", "start", "reconnect_button"};
    REQUIRE(tap_log.size() == expected_taps.size());
    REQUIRE(bridge.taps.size() == expected_taps.size());

    for (std::size_t i = 0; i < tap_log.size(); ++i) {
        const TapRecord& rec = tap_log[i];
        REQUIRE(rec.anchor == expected_taps[i]);
        const AnchorSpec* spec = anchorByName(anchors, rec.anchor);
        REQUIRE(spec != nullptr);
        if (spec == nullptr) continue;

        const int expected_x = spec->tapCenterX(aalc::test::kSceneWidth);
        const int expected_y = spec->tapCenterY(aalc::test::kSceneHeight);
        const int dx = rec.x - expected_x;
        const int dy = rec.y - expected_y;
        // RFC-001: +-3..5 px of randomised jitter per axis.
        REQUIRE(std::abs(dx) >= 3);
        REQUIRE(std::abs(dx) <= 5);
        REQUIRE(std::abs(dy) >= 3);
        REQUIRE(std::abs(dy) <= 5);
        REQUIRE(rec.duration_ms == spec->tap_duration_ms);
        REQUIRE(bridge.taps[i].x == rec.x);
        REQUIRE(bridge.taps[i].y == rec.y);
    }
    printTapReport(bridge, anchors);

    tel = engine.telemetry();
    std::printf(
        "  frames: pushed=%llu processed=%llu skipped_static=%llu invalid=%llu\n",
        static_cast<unsigned long long>(tel.frames_pushed),
        static_cast<unsigned long long>(tel.frames_processed),
        static_cast<unsigned long long>(tel.frames_skipped_static),
        static_cast<unsigned long long>(tel.frames_invalid));
    std::printf(
        "  taps=%llu transitions=%llu rounds=%llu cadence=%dms\n",
        static_cast<unsigned long long>(tel.taps),
        static_cast<unsigned long long>(tel.state_transitions),
        static_cast<unsigned long long>(tel.rounds_completed), tel.cadence_ms);
    std::printf(
        "  latency: last=%.3fms avg=%.3fms max=%.3fms  match avg=%.3fms\n",
        tel.last_frame_ms, tel.avg_frame_ms, tel.max_frame_ms,
        tel.avg_match_ms);
}

// ---------------------------------------------------------------------------
// Part 2: per-frame benchmark
// ---------------------------------------------------------------------------
double accumulate_ms(const std::vector<double>& samples) {
    double total = 0.0;
    for (double s : samples) total += s;
    return total / static_cast<double>(samples.size());
}

void runBenchmark(const std::vector<AnchorSpec>& anchors, int iterations) {
    std::printf(
        "\n== Part 2: per-frame benchmark (%d x 1280x720 diff + 2 ROI matches) ==\n",
        iterations);

    const AnchorSpec* winrate = anchorByName(anchors, "winrate");
    const AnchorSpec* start = anchorByName(anchors, "start");
    REQUIRE(winrate != nullptr);
    REQUIRE(start != nullptr);
    if (winrate == nullptr || start == nullptr) return;

    const SceneBuilder frame_a = makeScene(anchors, {"winrate", "start"}, 700);
    const SceneBuilder frame_b = makeScene(anchors, {"winrate", "start"}, 701);

    FrameDiffFilter diff(2);
    LumaFrame luma;
    TemplateMatcher winrate_matcher(winrate->tmpl, winrate->threshold);
    TemplateMatcher start_matcher(start->tmpl, start->threshold);

    std::vector<double> samples;
    std::vector<double> diff_samples;
    std::vector<double> match_samples;
    std::vector<double> full_search_samples;
    samples.reserve(static_cast<std::size_t>(iterations));
    diff_samples.reserve(static_cast<std::size_t>(iterations));
    match_samples.reserve(static_cast<std::size_t>(iterations));
    full_search_samples.reserve(static_cast<std::size_t>(iterations));

    int matches_found = 0;
    float last_win_score = 0.0f;
    float last_start_score = 0.0f;
    double total_ms = 0.0;
    for (int i = 0; i < iterations; ++i) {
        const SceneBuilder& scene = (i % 2 == 0) ? frame_a : frame_b;
        const FrameView frame = scene.view(i);

        // Diff gate alone: this is the "skip static/loading frames in < 1 ms"
        // requirement, so it gets its own stopwatch and assertion.
        const auto diff_begin = std::chrono::steady_clock::now();
        const FrameDiffFilter::Result d = diff.analyze(frame, luma);
        const auto diff_end = std::chrono::steady_clock::now();
        REQUIRE(d.changed);  // consecutive HUD serials must differ
        diff_samples.push_back(
            std::chrono::duration<double, std::milli>(diff_end - diff_begin)
                .count());

        const auto match_begin = std::chrono::steady_clock::now();
        const aalc::MatchResult win = winrate_matcher.match(luma, winrate->search);
        const aalc::MatchResult sta = start_matcher.match(luma, start->search);
        const auto match_end = std::chrono::steady_clock::now();
        match_samples.push_back(
            std::chrono::duration<double, std::milli>(match_end - match_begin)
                .count());

        // Worst case: search the anchor across the *whole* luma grid instead of
        // the tight ROI. If even this stays far below 30 ms there is headroom
        // for more anchors / OCR later.
        const auto full_begin = std::chrono::steady_clock::now();
        const aalc::MatchResult wc = winrate_matcher.match(luma, aalc::GridRect{});
        const auto full_end = std::chrono::steady_clock::now();
        full_search_samples.push_back(
            std::chrono::duration<double, std::milli>(full_end - full_begin)
                .count());
        REQUIRE(wc.found);
        REQUIRE(wc.grid_x == winrate->expected.x);
        REQUIRE(wc.grid_y == winrate->expected.y);

        const double ms =
            std::chrono::duration<double, std::milli>(match_end - diff_begin)
                .count();
        samples.push_back(ms);
        total_ms += ms;

        REQUIRE(win.found);
        REQUIRE(sta.found);
        REQUIRE(win.grid_x == winrate->expected.x);
        REQUIRE(win.grid_y == winrate->expected.y);
        REQUIRE(sta.grid_x == start->expected.x);
        REQUIRE(sta.grid_y == start->expected.y);
        last_win_score = win.score;
        last_start_score = sta.score;
        if (win.found && sta.found) ++matches_found;
    }

    std::sort(samples.begin(), samples.end());
    std::sort(diff_samples.begin(), diff_samples.end());
    std::sort(match_samples.begin(), match_samples.end());
    std::sort(full_search_samples.begin(), full_search_samples.end());
    const double diff_avg = accumulate_ms(diff_samples);
    const double match_avg = accumulate_ms(match_samples);
    const double full_avg = accumulate_ms(full_search_samples);
    const double min_ms = samples.front();
    const double max_ms = samples.back();
    const double avg_ms = total_ms / static_cast<double>(iterations);
    const double p95_ms =
        samples[static_cast<std::size_t>(std::ceil(0.95 * (samples.size() - 1)))];
    const double fps = 1000.0 / avg_ms;

    std::printf("  iterations      : %d\n", iterations);
    std::printf(
        "  matches found   : %d/%d (last scores: winrate %.3f >= %.3f, "
        "start %.3f >= %.3f)\n",
        matches_found, iterations, last_win_score, winrate->threshold,
        last_start_score, start->threshold);
    std::printf(
        "  breakdown (ms)  : frame-diff %.3f (median %.3f, max %.3f)  |  "
        "2 ROI matches %.3f (max %.3f)  |  full-grid search %.3f (max %.3f)\n",
        diff_avg, diff_samples[diff_samples.size() / 2], diff_samples.back(),
        match_avg, match_samples.back(), full_avg, full_search_samples.back());
    std::printf("  per frame (ms)  : min %.3f  p95 %.3f  max %.3f  avg %.3f\n",
                min_ms, p95_ms, max_ms, avg_ms);
    std::printf("  throughput      : %.0f frames/s (%.1f%% of a 30 ms budget)\n",
                fps, avg_ms / 30.0 * 100.0);
    std::printf("  pixels per frame: %d RGBA -> %d luma cells per scan\n",
                aalc::test::kSceneWidth * aalc::test::kSceneHeight,
                aalc::kLumaPixels);

    REQUIRE(diff_avg < 1.0);   // static-frame gate must stay under 1 ms
    REQUIRE(diff_avg + full_avg < 30.0);  // even a whole-screen search fits
    REQUIRE(avg_ms < 30.0);    // RFC-001 red line
    REQUIRE(avg_ms < 10.0);    // the slice must be comfortably better than the line
}

}  // namespace

int main() {
    std::printf("AALC-Android native core — smoke demo (RFC-001 vertical slice)\n");
    std::printf("build: C++20, %s\n\n",
#ifdef NDEBUG
                "Release"
#else
                "Debug"
#endif
    );

    const std::vector<AnchorSpec> anchors = aalc::buildDefaultAnchors();
    REQUIRE(anchors.size() == 6);

    runStateMachineWalkthrough(anchors);
    runBenchmark(anchors, 20);

    if (g_failures == 0) {
        std::printf("\nRESULT: PASS (0 failures)\n");
        return 0;
    }
    std::printf("\nRESULT: FAIL (%d checks failed)\n", g_failures);
    return 1;
}
