// test_main.cpp
// ---------------------------------------------------------------------------
// WHAT THIS FILE DOES
//   Unit tests for the hub's pure logic and storage. No test framework is needed: each TEST(...)
//   below registers itself, main() at the bottom runs them all, and CHECK(...) records a failure.
//   Run with:  python ips.py test      (exit code 0 = all passed)
//   Covered: homography math, cursor mapping, pinch hysteresis, swipe, home, hand loss, dead zone,
//            two-camera fusion (including the pose-change bug fix), the blob store + SQLite catalog, and the
//            automatic surface calibration (validation, clamping, the hub side of the agent protocol).
// ---------------------------------------------------------------------------
// Minimal self-contained tests (no framework). Run: ips_tests
#include <cstdio>
#include <filesystem>

#include "hub.hpp"
#include <thread>
#include "camview.hpp"
#include "gesture.hpp"
#include "storage.hpp"
#include "slides.hpp"

using namespace ips;
// Counters for the final summary: failed checks and total checks run.
static int g_fail = 0, g_run = 0;
// CHECK(cond): count it, and print the file/line if the condition is false.
#define CHECK(c) do { ++g_run; if (!(c)) { ++g_fail; std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)
// TEST(name): defines a test function and registers it in a list so main() can run it.
#define TEST(name) static void name(); static struct R_##name { R_##name() { tests().push_back({#name, name}); } } r_##name; static void name()
struct T { const char* n; void (*f)(); };
static std::vector<T>& tests() { static std::vector<T> v; return v; }

// Helper: how many gestures of a given kind are in a list.
static int count(const std::vector<Gesture>& v, const char* k) {
  int n = 0;
  for (auto& g : v) if (g.kind == k) ++n;
  return n;
}

// The 4 points used to solve the homography must map exactly onto their targets,
// and a point in the middle must land in the middle of the screen.
TEST(homography_maps_corners) {
  std::array<Vec2, 4> src{{{0.2, 0.2}, {0.8, 0.25}, {0.85, 0.8}, {0.15, 0.75}}};
  std::array<Vec2, 4> dst{{{192, 108}, {1728, 108}, {1728, 972}, {192, 972}}};
  Homography h;
  CHECK(solve_homography(src, dst, h));
  for (int i = 0; i < 4; ++i) {
    Vec2 p = h.apply(src[i]);
    CHECK(std::fabs(p.x - dst[i].x) < 1e-6 && std::fabs(p.y - dst[i].y) < 1e-6);
  }
  Vec2 mid = h.apply({0.5, 0.5});
  CHECK(mid.x > 800 && mid.x < 1100 && mid.y > 400 && mid.y < 700);
}

// Four points on one line cannot define a mapping: the solver must refuse, not return garbage.
TEST(homography_rejects_degenerate) {
  std::array<Vec2, 4> src{{{0, 0}, {1, 1}, {2, 2}, {3, 3}}};  // collinear
  std::array<Vec2, 4> dst{{{0, 0}, {1, 0}, {1, 1}, {0, 1}}};
  Homography h;
  CHECK(!solve_homography(src, dst, h));
}

// Before calibration, a camera point (0..1) is simply scaled to the screen size.
TEST(mapper_uncalibrated_scales_to_screen) {
  Mapper m(1000, 500);
  Vec2 p = m.to_px(0, {0.5, 0.5});
  CHECK(std::fabs(p.x - 500) < 1e-9 && std::fabs(p.y - 250) < 1e-9);
}

// Thumb-index ratio wobbles between the two thresholds: that must produce exactly ONE click,
// not a flickering series of clicks.
TEST(pinch_hysteresis_one_click) {
  GestureConfig c;
  RuleRecognizer r(c, 1920, 1080);
  std::vector<Gesture> all;
  const double ratios[] = {0.9, 0.5, 0.3, 0.22, 0.30, 0.35, 0.28, 0.24, 0.39, 0.35, 0.45, 0.8};  // wobbles between thresholds
  int64_t t = 1'000'000;
  for (double ratio : ratios) {
    Fused f; f.present = true; f.tip_px = {900, 500}; f.ratio = ratio; f.open = false;
    for (auto& g : r.update(f, t)) all.push_back(g);
    t += 33'000;
  }
  CHECK(count(all, "down") == 1);
  CHECK(count(all, "up") == 1);
}

// An open palm moving quickly to the right must produce exactly one 'right' swipe (and no 'home').
TEST(swipe_right_detected_once) {
  GestureConfig c;
  RuleRecognizer r(c, 1920, 1080);
  std::vector<Gesture> all;
  int64_t t = 1'000'000;
  for (int i = 0; i < 12; ++i) {
    Fused f; f.present = true; f.open = true; f.ratio = 1.0; f.palm_px = {300.0 + 100 * i, 500};
    for (auto& g : r.update(f, t)) all.push_back(g);
    t += 33'000;
  }
  CHECK(count(all, "swipe") == 1);
  for (auto& g : all) if (g.kind == "swipe") CHECK(g.dir == "right");
  CHECK(count(all, "home") == 0);
}

// Slow drifting of an open palm must NOT count as a swipe.
TEST(slow_palm_motion_is_not_a_swipe) {
  GestureConfig c;
  RuleRecognizer r(c, 1920, 1080);
  std::vector<Gesture> all;
  int64_t t = 1'000'000;
  for (int i = 0; i < 40; ++i) {
    Fused f; f.present = true; f.open = true; f.ratio = 1.0; f.palm_px = {300.0 + 5 * i, 500};
    for (auto& g : r.update(f, t)) all.push_back(g);
    t += 33'000;
  }
  CHECK(count(all, "swipe") == 0);
}

// An open palm held still: no 'home' before about 1 second, exactly one after that (latched, no repeats).
TEST(home_after_hold) {
  GestureConfig c;
  RuleRecognizer r(c, 1920, 1080);
  int homes_before = 0, homes_after = 0;
  int64_t t = 1'000'000;
  for (int i = 0; i < 50; ++i) {  // 50 * 33 ms = 1.65 s
    Fused f; f.present = true; f.open = true; f.ratio = 1.0; f.palm_px = {960, 540};
    int h = count(r.update(f, t), "home");
    if (t - 1'000'000 < 950'000) homes_before += h; else homes_after += h;
    t += 33'000;
  }
  CHECK(homes_before == 0);
  CHECK(homes_after == 1);  // latched: no repeat while the palm stays up
}

// If the hand disappears while pinching, the click is released and the cursor hidden.
TEST(hand_lost_releases_and_hides) {
  GestureConfig c;
  RuleRecognizer r(c, 1920, 1080);
  int64_t t = 1'000'000;
  for (int i = 0; i < 3; ++i) { Fused f; f.present = true; f.tip_px = {500, 500}; f.ratio = 0.1; r.update(f, t); t += 33'000; }
  Fused none;
  auto g = r.update(none, t);
  CHECK(count(g, "up") == 1);
  CHECK(count(g, "hide") == 1);
}

// Tiny 2 px jitter inside a 10 px dead zone must not generate a stream of move events.
TEST(dead_zone_suppresses_jitter) {
  GestureConfig c;
  c.dead_zone_px = 10;
  RuleRecognizer r(c, 1920, 1080);
  int moves = 0;
  int64_t t = 1'000'000;
  for (int i = 0; i < 30; ++i) {
    Fused f; f.present = true; f.ratio = 1.0; f.tip_px = {900.0 + (i % 2) * 2, 500};  // 2 px jitter
    moves += count(r.update(f, t), "move");
    t += 33'000;
  }
  CHECK(moves == 1);  // only the first position is emitted
}

// Helper: a hand whose 21 landmarks are all at one point (enough for position/confidence tests).
static Hand hand_at(double x, double y, float score) {
  Hand h; h.score = score;
  for (int i = 0; i < 21; ++i) { h.xyz[i * 3] = float(x); h.xyz[i * 3 + 1] = float(y); }
  return h;
}

// Two cameras disagree: the result leans toward the more confident one, and a camera that
// stops reporting is ignored after the stale timeout.
TEST(fusion_weights_by_confidence_and_drops_stale) {
  Mapper m(1000, 1000);
  Fuser fu;
  HandFrame a; a.camera = 0; a.hands = {hand_at(0.40, 0.5, 0.9f)};
  HandFrame b; b.camera = 1; b.hands = {hand_at(0.60, 0.5, 0.3f)};
  fu.update(a, m, 1'000'000);
  fu.update(b, m, 1'010'000);
  Fused f = fu.fuse(1'020'000, 150'000);
  CHECK(f.present);
  CHECK(f.tip_px.x > 400 && f.tip_px.x < 500);  // pulled toward the confident camera (expect 450)
  CHECK(fu.active_cameras(1'020'000, 150'000) == 2);
  Fused stale = fu.fuse(2'000'000, 150'000);
  CHECK(!stale.present);
  fu.update(a, m, 3'000'000);
  CHECK(std::fabs(fu.fuse(3'010'000, 150'000).tip_px.x - 400) < 0.01);  // camera 1 is stale, camera 0 alone
}


// (helper below builds a hand with realistic finger positions, so open palm vs pointing can be told apart)
// A hand with real finger geometry: open palm centred at (px,py), or pointing with the index tip there.
static Hand pose_hand(bool open, double px, double py, float score) {
  Hand h; h.score = score;
  double wx = open ? px : px + 0.04, wy = open ? py + 0.15 : py + 0.32;
  auto set = [&](int i, double x, double y) { h.xyz[i * 3] = float(x); h.xyz[i * 3 + 1] = float(y); };
  set(0, wx, wy);
  set(1, wx - .04, wy - .04); set(2, wx - .06, wy - .08); set(3, wx - .08, wy - .12); set(4, wx - .09, wy - .16);
  const double dx[4] = {-0.04, 0.0, 0.035, 0.065};
  for (int f = 0; f < 4; ++f) {
    int b = 5 + 4 * f; double mx = wx + dx[f], my = wy - 0.15; bool ext = f == 0 || open;
    set(b, mx, my);
    set(b + 1, mx, ext ? my - .07 : my - .04); set(b + 2, mx, ext ? my - .12 : my); set(b + 3, mx, ext ? my - .17 : my + .03);
  }
  return h;
}

// Regression test for a real bug: when the cameras notice the pose change one frame apart,
// fusion must not average two different poses and invent a swipe.
TEST(staggered_pose_change_across_cameras_is_not_a_swipe) {
  Mapper m(1920, 1080);
  Fuser fu;
  RuleRecognizer r(GestureConfig{}, 1920, 1080);
  std::vector<Gesture> all;
  int64_t t = 1'000'000;
  auto feed = [&](int cam, Hand h) {
    HandFrame f; f.camera = cam; f.hands = {h};
    fu.update(f, m, t);
    for (auto& g : r.update(fu.fuse(t, 150'000), t)) all.push_back(g);
    t += 8'000;
  };
  for (int i = 0; i < 20; ++i) { feed(0, pose_hand(false, 0.55, 0.5, .95f)); feed(1, pose_hand(false, 0.55, 0.5, .85f)); }
  // camera 0 sees the open palm one frame before camera 1 does
  feed(0, pose_hand(true, 0.15, 0.5, .95f));
  for (int i = 0; i < 30; ++i) { feed(1, pose_hand(true, 0.15, 0.5, .85f)); feed(0, pose_hand(true, 0.15, 0.5, .95f)); }
  CHECK(count(all, "swipe") == 0);
}

// Record a fake session (events + two cameras of video), then check that the files exist on disk
// and that the SQLite catalog holds only correct keys, URIs and sizes that point at them.
TEST(storage_catalog_points_at_blobs) {
  namespace fs = std::filesystem;
  fs::path tmp = fs::temp_directory_path() / "ips_test_storage";
  std::error_code ec0;
  fs::remove_all(tmp, ec0);
  auto blobs = make_blob_store("file:" + (tmp / "blobs").generic_string());
  auto catp = std::make_unique<Catalog>((tmp / "t.db").generic_string());
  Catalog& cat = *catp;
  int64_t sid = 0;
  {
    SessionRecorder rec(cat, *blobs, "testpi", "unit", true, true);
    sid = rec.session_id();
    rec.event({{"t", "hands"}, {"n", 1}});
    rec.event({{"t", "act"}, {"kind", "down"}});
    const uint8_t jpeg[4] = {0xFF, 0xD8, 0xFF, 0xD9};
    rec.frame(0, jpeg, 4);
    rec.frame(1, jpeg, 4);
  }  // destructor closes
  json a = cat.assets();
  CHECK(a.size() == 3);
  bool saw_video = false, saw_events = false;
  for (auto& row : a) {
    CHECK(row["bytes"].get<int64_t>() > 0);
    std::string uri = row["uri"], key = row["key"];
    CHECK(uri.rfind("file:///", 0) == 0);
    CHECK(uri.size() > key.size() && uri.compare(uri.size() - key.size(), key.size(), key) == 0);
    CHECK(fs::exists(tmp / "blobs" / key));
    if (row["kind"] == "video_mjpeg") saw_video = true;
    if (row["kind"] == "events_ndjson") saw_events = true;
  }
  CHECK(saw_video && saw_events);
  CHECK(cat.assets("video_mjpeg").size() == 2);
  json s = cat.sessions();
  CHECK(s.size() == 1 && s[0]["id"].get<int64_t>() == sid && !s[0]["ended_utc"].get<std::string>().empty());
  bool threw = false;
  try { make_blob_store("s3://bucket/x"); } catch (const std::exception&) { threw = true; }
  CHECK(threw);
  catp.reset();  // close the database before deleting its folder
  std::error_code ec1;
  fs::remove_all(tmp, ec1);
}

// Runs every registered test, prints ok/FAIL per test and a summary, and returns non-zero on failure.
// ============================================================================================
// Johnny's motion engine -> gestures (EdgeAdapter), and the hub's "hub" / "edge" gesture_source modes
// ============================================================================================

// A hand as Johnny's engine reports it (normalized fingertip), and a whole motion result with events.
static json m_hand(int id, double x, double y, bool detected = true) {
	return {{"id", id}, {"handedness", "Right"}, {"detected", detected}, {"predicted", !detected},
					{"tip", {x, y}}, {"center", {x, y}}, {"pinching", false}};
}
static json m_event(const char *type, int hand = 1) { return {{"type", type}, {"hand_id", hand}}; }
static json motion_of(std::vector<json> hands, std::vector<json> events = {}) {
	json m = {{"hands", json::array()}, {"detected_hands", 0}, {"events", json::array()}};
	int detected = 0;
	for (auto &h : hands) {
		m["hands"].push_back(h);
		if (h["detected"].get<bool>()) ++detected;
	}
	for (auto &e : events) m["events"].push_back(e);
	m["detected_hands"] = detected;
	return m;
}
static std::string kinds(const std::vector<Gesture> &g) {
	std::string s;
	for (auto &x : g) s += (s.empty() ? "" : ",") + x.kind;
	return s;
}

TEST(edge_cursor_maps_the_fingertip_to_pixels) {
	Mapper m(1000, 500);
	EdgeAdapter a(6);
	auto g = a.update(motion_of({m_hand(1, 0.25, 0.5)}), m, 0, 1000);
	CHECK(g.size() == 1 && g[0].kind == "move");
	CHECK(std::fabs(g[0].x - 250) < 1e-6 && std::fabs(g[0].y - 250) < 1e-6);
}

TEST(edge_dead_zone_hides_tiny_movements) {
	Mapper m(1000, 500);
	EdgeAdapter a(6);
	a.update(motion_of({m_hand(1, 0.500, 0.5)}), m, 0, 1000);
	CHECK(a.update(motion_of({m_hand(1, 0.502, 0.5)}), m, 0, 2000).empty());  // 2 px: ignored
	CHECK(kinds(a.update(motion_of({m_hand(1, 0.540, 0.5)}), m, 0, 3000)) == "move");  // 38 px: reported
}

TEST(edge_pinch_gives_one_down_then_one_up) {
	Mapper m(1000, 500);
	EdgeAdapter a(6);
	a.update(motion_of({m_hand(1, 0.5, 0.5)}), m, 0, 1000);
	CHECK(kinds(a.update(motion_of({m_hand(1, 0.5, 0.5)}, {m_event("PINCH_START")}), m, 0, 2000)) == "down");
	CHECK(a.update(motion_of({m_hand(1, 0.5, 0.5)}, {m_event("PINCH_START")}), m, 0, 3000).empty());  // repeat ignored
	CHECK(kinds(a.update(motion_of({m_hand(1, 0.5, 0.5)}, {m_event("PINCH_END")}), m, 0, 4000)) == "up");
	CHECK(a.update(motion_of({m_hand(1, 0.5, 0.5)}, {m_event("PINCH_END")}), m, 0, 5000).empty());  // stray end ignored
}

TEST(edge_move_is_reported_before_the_click_in_the_same_frame) {
	Mapper m(1000, 500);
	EdgeAdapter a(6);
	auto g = a.update(motion_of({m_hand(1, 0.3, 0.5)}, {m_event("PINCH_START")}), m, 0, 1000);
	CHECK(kinds(g) == "move,down");
	CHECK(std::fabs(g[1].x - 300) < 1e-6);  // the click happens where the cursor is
}

TEST(edge_only_the_controlling_hand_can_click) {
	Mapper m(1000, 500);
	EdgeAdapter a(6);
	json two = {m_hand(1, 0.2, 0.5), m_hand(2, 0.8, 0.5)};
	auto g = a.update(motion_of({two[0], two[1]}, {m_event("PINCH_START", 2)}), m, 0, 1000);
	CHECK(kinds(g) == "move");  // the second hand pinching does not click
}

TEST(edge_cursor_follows_the_lowest_id_hand) {
	Mapper m(1000, 500);
	EdgeAdapter a(6);
	auto g = a.update(motion_of({m_hand(2, 0.8, 0.5), m_hand(1, 0.2, 0.5)}), m, 0, 1000);
	CHECK(g.size() == 1 && std::fabs(g[0].x - 200) < 1e-6);
}

TEST(edge_lost_hand_releases_the_pinch_and_hides_once) {
	Mapper m(1000, 500);
	EdgeAdapter a(6);
	a.update(motion_of({m_hand(1, 0.5, 0.5)}, {m_event("PINCH_START")}), m, 0, 1000);
	CHECK(kinds(a.update(motion_of({}), m, 0, 2000)) == "up,hide");
	CHECK(a.update(motion_of({}), m, 0, 3000).empty());  // nothing more once hidden
}

TEST(edge_a_merely_predicted_hand_counts_as_no_hand) {
	Mapper m(1000, 500);
	EdgeAdapter a(6);
	a.update(motion_of({m_hand(1, 0.5, 0.5)}), m, 0, 1000);
	CHECK(kinds(a.update(motion_of({m_hand(1, 0.5, 0.5, false)}), m, 0, 2000)) == "hide");
}

TEST(edge_changing_the_controlling_hand_releases_the_old_pinch) {
	Mapper m(1000, 500);
	EdgeAdapter a(6);
	a.update(motion_of({m_hand(1, 0.3, 0.5)}, {m_event("PINCH_START")}), m, 0, 1000);
	auto g = a.update(motion_of({m_hand(2, 0.7, 0.5)}), m, 0, 2000);  // hand 1 left, hand 2 took over
	CHECK(kinds(g) == "up,move");
}

TEST(edge_swipes_map_to_four_directions) {
	Mapper m(1000, 500);
	const char *types[4] = {"SWIPE_LEFT", "SWIPE_RIGHT", "SWIPE_UP", "SWIPE_DOWN"};
	const char *dirs[4] = {"left", "right", "up", "down"};
	for (int i = 0; i < 4; ++i) {
		EdgeAdapter a(6);
		auto g = a.update(motion_of({m_hand(1, 0.5, 0.5)}, {m_event(types[i])}), m, 0, 1000);
		CHECK(g.size() == 2 && g[1].kind == "swipe" && g[1].dir == dirs[i]);
	}
}

TEST(edge_zoom_maps_to_in_and_out) {
	Mapper m(1000, 500);
	EdgeAdapter a(6);
	auto g = a.update(motion_of({m_hand(1, 0.5, 0.5)}, {m_event("ZOOM_IN")}), m, 0, 1000);
	CHECK(g.size() == 2 && g[1].kind == "zoom" && g[1].dir == "in");
	g = a.update(motion_of({m_hand(1, 0.5, 0.5)}, {m_event("ZOOM_OUT")}), m, 0, 2000);
	CHECK(g.size() == 1 && g[0].kind == "zoom" && g[0].dir == "out");
}

TEST(edge_cursor_uses_the_calibration) {
	Mapper m(1000, 500);
	Homography h;
	h.h = {2, 0, 0, 0, 2, 0, 0, 0, 1};  // a made-up calibration that doubles every coordinate (as fractions of the screen)
	m.set(0, h);
	EdgeAdapter a(0);
	auto g = a.update(motion_of({m_hand(1, 0.25, 0.25)}), m, 0, 1000);
	CHECK(g.size() == 1 && std::fabs(g[0].x - 500) < 1e-9 && std::fabs(g[0].y - 250) < 1e-9);  // doubled (0.5) as a fraction of a 1000x500 screen
	auto other = a.update(motion_of({m_hand(1, 0.25, 0.25)}), m, 1, 2000);  // camera 1 is uncalibrated: plain scaling
	CHECK(other.size() == 1 && std::fabs(other[0].x - 250) < 1e-6);
}

TEST(edge_garbage_input_never_throws) {
	Mapper m(1000, 500);
	EdgeAdapter a(6);
	CHECK(a.update(json("garbage"), m, 0, 1000).empty());
	CHECK(a.update(json::object(), m, 0, 2000).empty());
	CHECK(a.update(json{{"hands", "oops"}}, m, 0, 3000).empty());
	json bad_tip = {{"hands", json::array({{{"id", 1}, {"detected", true}, {"tip", {"a", "b"}}}})}};
	CHECK(a.update(bad_tip, m, 0, 4000).empty());  // wrong types: the whole frame is ignored
	json no_tip = {{"hands", json::array({{{"id", 1}, {"detected", true}}})}};
	CHECK(kinds(a.update(no_tip, m, 0, 5000)) == "move");  // missing tip: treated as the screen centre, no crash
}

TEST(edge_reset_forgets_everything) {
	Mapper m(1000, 500);
	EdgeAdapter a(6);
	a.update(motion_of({m_hand(1, 0.5, 0.5)}, {m_event("PINCH_START")}), m, 0, 1000);
	a.reset();
	CHECK(a.update(motion_of({}), m, 0, 2000).empty());  // no phantom "up" or "hide" after a reset
}

// ---- the whole hub, in both modes ----------------------------------------------------------------

// A real Hub in a temporary folder whose display output is captured (no network involved).
struct HubFixture {
	std::filesystem::path dir;
	std::unique_ptr<Hub> hub;
	std::vector<json> all, actions;
	explicit HubFixture(const std::string &source) {
		static int counter = 0;
		dir = std::filesystem::temp_directory_path() / ("ips_hub_test_" + std::to_string(++counter));
		std::error_code ec;
		std::filesystem::remove_all(dir, ec);
		Config c;
		c.db_path = (dir / "t.db").generic_string();
		c.blob_uri = "file:" + (dir / "blobs").generic_string();
		c.calib_path = (dir / "calib.json").generic_string();
		c.gesture_source = source;
		c.screen_w = 1000;
		c.screen_h = 500;
		c.gesture.calib_hold_ms = 60;  // short hold / gap so the calibration tests run quickly
		c.gesture.calib_gap_ms = 100;
		hub = std::make_unique<Hub>(c);
		hub->add_display([this](const std::string &s) {
			json j = json::parse(s);
			all.push_back(j);
			if (j.value("t", "") == "action") actions.push_back(j);
			return true;
		});
	}
	~HubFixture() {
		hub.reset();
		std::error_code ec;
		std::filesystem::remove_all(dir, ec);
	}
	int count(const std::string &kind) const {
		int n = 0;
		for (auto &a : actions) if (a.value("kind", "") == kind) ++n;
		return n;
	}
	const json *first(const std::string &kind) const {
		for (auto &a : actions) if (a.value("kind", "") == kind) return &a;
		return nullptr;
	}
};

static uint64_t g_seq = 0;
static json hands_msg(int cam, const std::vector<Hand> &hs, json motion = nullptr) {
	json j = {{"t", "hands"}, {"cam", cam}, {"seq", ++g_seq}, {"ts", wall_us()}, {"track_ms", 10.0}, {"hands", json::array()}};
	for (auto &h : hs) {
		json pts = json::array();
		for (int i = 0; i < 21; ++i) pts.push_back({h.xyz[i * 3], h.xyz[i * 3 + 1], 0.0});
		j["hands"].push_back({{"right", true}, {"score", h.score}, {"pts", pts}});
	}
	if (!motion.is_null()) j["motion"] = motion;
	return j;
}
// Our own recognizer's view of a pinch: bring the thumb tip (landmark 4) onto the index tip (landmark 8).
static Hand pinched(Hand h) {
	for (int k = 0; k < 2; ++k) h.xyz[4 * 3 + k] = h.xyz[8 * 3 + k] + 0.004f;
	return h;
}

TEST(hub_mode_acts_on_our_rules_and_only_counts_the_edge_events) {
	HubFixture f("hub");
	f.hub->on_hands(hands_msg(0, {pose_hand(false, 0.5, 0.5, .95f)}, motion_of({m_hand(1, 0.25, 0.5)}, {m_event("PINCH_START")})));
	CHECK(f.count("down") == 0);                      // the edge engine's pinch did NOT click
	const json *mv = f.first("move");
	CHECK(mv && std::abs((*mv)["x"].get<int>() - 500) <= 1);  // the cursor is where OUR recognizer put it (0.5), not his (0.25)
	json s = f.hub->status();
	CHECK(s["gesture_source"] == "hub");
	CHECK(s["compare"]["edge"]["down"] == 1);         // but it was counted for comparison
	CHECK(!s["compare"]["hub"].contains("down"));
}

TEST(edge_mode_acts_on_johnnys_events) {
	HubFixture f("edge");
	f.hub->on_hands(hands_msg(0, {pose_hand(false, 0.5, 0.5, .95f)}, motion_of({m_hand(1, 0.25, 0.5)}, {m_event("PINCH_START")})));
	CHECK(f.count("down") == 1);
	const json *mv = f.first("move");
	CHECK(mv && std::abs((*mv)["x"].get<int>() - 250) <= 1);  // the cursor follows HIS fingertip (0.25 of 1000 px)
	json s = f.hub->status();
	CHECK(s["gesture_source"] == "edge");
	CHECK(s["gesture_counts"]["down"] == 1);
	CHECK(s["compare"]["edge"]["down"] == 1);
}

TEST(both_engines_agree_on_an_obvious_pinch_and_only_one_clicks) {
	HubFixture f("hub");
	f.hub->on_hands(hands_msg(0, {pinched(pose_hand(false, 0.5, 0.5, .95f))}, motion_of({m_hand(1, 0.5, 0.5)}, {m_event("PINCH_START")})));
	json s = f.hub->status();
	CHECK(s["compare"]["hub"]["down"] == 1 && s["compare"]["edge"]["down"] == 1);
	CHECK(f.count("down") == 1);  // never a double click
}

TEST(edge_mode_falls_back_to_our_rules_when_no_motion_data_arrives) {
	HubFixture f("edge");
	f.hub->on_hands(hands_msg(0, {pinched(pose_hand(false, 0.5, 0.5, .95f))}));  // no "motion" key (agent started with --no-motion)
	CHECK(f.count("down") == 1);
	CHECK(f.hub->status()["motion_frames"] == 0);
}

TEST(edge_mode_follows_a_single_camera) {
	HubFixture f("edge");
	f.hub->on_hands(hands_msg(0, {pose_hand(false, 0.5, 0.5, .95f)}, motion_of({m_hand(1, 0.5, 0.5)})));
	f.hub->on_hands(hands_msg(1, {pose_hand(false, 0.5, 0.5, .95f)}, motion_of({m_hand(1, 0.5, 0.5)}, {m_event("PINCH_START")})));
	CHECK(f.count("down") == 0);  // camera 1's pinch is ignored: edge mode follows camera 0
	CHECK(!f.hub->status()["compare"]["edge"].contains("down"));
}

TEST(swipes_and_zooms_reach_the_display) {
	HubFixture f("edge");
	f.hub->on_hands(hands_msg(0, {pose_hand(false, 0.5, 0.5, .95f)}, motion_of({m_hand(1, 0.5, 0.5)}, {m_event("SWIPE_LEFT"), m_event("ZOOM_IN")})));
	const json *sw = f.first("swipe");
	const json *zm = f.first("zoom");
	CHECK(sw && (*sw)["detail"] == "left");
	CHECK(zm && (*zm)["detail"] == "in");
}

TEST(status_reports_how_many_frames_carried_motion_data) {
	HubFixture f("hub");
	for (int i = 0; i < 5; ++i) f.hub->on_hands(hands_msg(0, {pose_hand(false, 0.5, 0.5, .95f)}, motion_of({m_hand(1, 0.5, 0.5)})));
	for (int i = 0; i < 3; ++i) f.hub->on_hands(hands_msg(0, {pose_hand(false, 0.5, 0.5, .95f)}));
	CHECK(f.hub->status()["motion_frames"] == 5);
}

TEST(a_malformed_motion_field_does_not_break_the_hub) {
	HubFixture f("edge");
	json msg = hands_msg(0, {pose_hand(false, 0.5, 0.5, .95f)});
	msg["motion"] = "not an object";
	f.hub->on_hands(msg);  // falls back to our rules, no crash
	msg["motion"] = {{"hands", 5}, {"events", "x"}};
	f.hub->on_hands(msg);
	CHECK(f.hub->status()["bad_messages"] == 0);
}

TEST(edge_mode_still_provides_home_from_our_rules) {
	HubFixture f("edge");
	// An open palm held still for over a second: Johnny's engine has no such gesture, ours does.
	Hand palm = pose_hand(true, 0.5, 0.5, .95f);
	auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(1250);
	while (std::chrono::steady_clock::now() < end) {
		f.hub->on_hands(hands_msg(0, {palm}, motion_of({m_hand(1, 0.5, 0.5)})));
		std::this_thread::sleep_for(std::chrono::milliseconds(33));
	}
	CHECK(f.count("home") == 1);
}

// A deliberate calibration press with Johnny's engine: pinch, hold still past calib_hold_ms, release, then pause past calib_gap_ms.
static void calib_press(HubFixture &f, double x, double y) {
	Hand h = pose_hand(false, x, y, .95f);
	f.hub->on_hands(hands_msg(0, {h}, motion_of({m_hand(1, x, y)}, {m_event("PINCH_START")})));
	auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(90);
	while (std::chrono::steady_clock::now() < end) {
		f.hub->on_hands(hands_msg(0, {h}, motion_of({m_hand(1, x, y)})));
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	f.hub->on_hands(hands_msg(0, {h}, motion_of({m_hand(1, x, y)}, {m_event("PINCH_END")})));
	std::this_thread::sleep_for(std::chrono::milliseconds(120));
}
static bool calib_done(const HubFixture &f) {
	for (auto &j : f.all) if (j.value("t", "") == "calib" && j.value("done", false)) return true;
	return false;
}

TEST(calibration_works_with_pinches_from_the_edge_engine) {
	HubFixture f("edge");
	f.hub->calibrate_start();
	const double xs[4] = {0.2, 0.8, 0.8, 0.2}, ys[4] = {0.2, 0.2, 0.8, 0.8};  // roughly where the four markers are
	for (int i = 0; i < 4; ++i) calib_press(f, xs[i], ys[i]);
	CHECK(f.count("down") == 0);  // the pinches were consumed by calibration, not delivered as clicks
	bool done = false;
	for (auto &j : f.all) if (j.value("t", "") == "calib" && j.value("done", false)) done = j["cameras_calibrated"] == 1;
	CHECK(done);
	CHECK(f.hub->status()["cameras"]["0"]["calibrated"] == true);
}

TEST(gesture_source_setting_is_read_from_the_config_file) {
	namespace fs = std::filesystem;
	fs::path dir = fs::temp_directory_path() / "ips_cfg_test";
	std::error_code ec;
	fs::remove_all(dir, ec);
	fs::create_directories(dir);
	auto load = [&](const std::string &text) {
		std::ofstream(dir / "c.json") << text;
		return Config::load((dir / "c.json").generic_string()).gesture_source;
	};
	CHECK(load("{}") == "hub");                                        // default
	CHECK(load("{\"gesture_source\": \"edge\"}") == "edge");
	CHECK(load("{\"gesture_source\": \"hub\"}") == "hub");
	CHECK(load("{\"gesture_source\": \"bogus\"}") == "hub");           // invalid value: safe default
	CHECK(load("// a comment\n{\"gesture_source\": \"edge\" /* inline */}") == "edge");  // comments are allowed
	fs::remove_all(dir, ec);
}
// ---- calibration must not depend on the display size at the moment it was made ------------------------------------

TEST(calibrated_mapping_scales_with_the_display_size) {
	Mapper m(1000, 500);
	Homography identity;  // camera (0..1) -> fraction of the screen (0..1)
	m.set(0, identity);
	Vec2 a = m.to_px(0, {0.25, 0.5});
	CHECK(std::fabs(a.x - 250) < 1e-9 && std::fabs(a.y - 250) < 1e-9);
	m.set_screen(2000, 1000);  // the display window changes size AFTER calibration (e.g. kiosk instead of a window)
	Vec2 b = m.to_px(0, {0.25, 0.5});
	CHECK(std::fabs(b.x - 500) < 1e-9 && std::fabs(b.y - 500) < 1e-9);  // still the same spot on the picture
}

TEST(saved_calibration_round_trips_and_is_marked_as_fractions) {
	Mapper m(1000, 500);
	Homography h;
	h.h = {1.5, 0, -0.1, 0, 1.5, -0.1, 0, 0, 1};
	m.set(0, h);
	json saved = m.to_json();
	CHECK(saved["normalized"] == true);
	Mapper loaded(1000, 500);
	loaded.from_json(saved);
	CHECK(loaded.calibrated(0));
	Vec2 a = m.to_px(0, {0.4, 0.4}), b = loaded.to_px(0, {0.4, 0.4});
	CHECK(std::fabs(a.x - b.x) < 1e-9 && std::fabs(a.y - b.y) < 1e-9);
}

TEST(old_pixel_calibration_files_are_ignored_instead_of_misused) {
	json old = {{"screen", {1000, 500}}, {"cams", {{"0", {2000, 0, 0, 0, 1000, 0, 0, 0, 1}}}}};  // no "normalized" key
	Mapper m(1000, 500);
	m.from_json(old);
	CHECK(!m.calibrated(0));
}

TEST(calibration_made_at_one_display_size_still_fits_after_a_resize) {
	HubFixture f("edge");
	f.hub->calibrate_start();
	const double xs[4] = {0.2, 0.8, 0.8, 0.2}, ys[4] = {0.2, 0.2, 0.8, 0.8};
	for (int i = 0; i < 4; ++i) calib_press(f, xs[i], ys[i]);
	CHECK(f.hub->status()["cameras"]["0"]["calibrated"] == true);
	f.actions.clear();
	f.hub->on_hands(hands_msg(0, {pose_hand(false, 0.5, 0.5, .95f)}, motion_of({m_hand(1, 0.5, 0.5)})));
	const json *before = f.first("move");
	CHECK(before && std::abs((*before)["x"].get<int>() - 500) <= 12);   // middle of a 1000 px wide screen
	f.hub->set_display_size(2000, 1000);                                  // the page was reloaded at another size
	f.actions.clear();
	f.hub->on_hands(hands_msg(0, {pose_hand(false, 0.5, 0.5, .95f)}, motion_of({m_hand(1, 0.5, 0.5)})));
	const json *after = f.first("move");
	CHECK(after && std::abs((*after)["x"].get<int>() - 1000) <= 25);    // the same camera spot is still the middle, now of a 2000 px wide screen
}
// ---- calibration: only a held, still pinch counts (stray pinches used to advance the markers) ----------------------

TEST(calib_hold_ignores_a_quick_pinch) {
	GestureConfig c;  // 500 ms hold
	CalibHold ch(c);
	std::map<int, Vec2> tips{{0, {0.2, 0.2}}}, s;
	ch.on_down(0, tips);
	CHECK(!ch.on_frame(100'000, tips, s));
	ch.on_up();                                  // released after 0.1 s: a flicker, not a press
	CHECK(!ch.on_frame(600'000, tips, s));
}

TEST(calib_hold_ignores_a_pinch_while_the_hand_moves) {
	GestureConfig c;
	CalibHold ch(c);
	std::map<int, Vec2> s;
	ch.on_down(0, {{0, {0.2, 0.2}}});
	for (int i = 1; i <= 10; ++i)                // the hand sweeps across the view while pinched
		CHECK(!ch.on_frame(i * 60'000, {{0, {0.2 + 0.03 * i, 0.2}}}, s));
}

TEST(calib_hold_accepts_a_held_still_pinch_and_averages_the_tip) {
	GestureConfig c;
	CalibHold ch(c);
	std::map<int, Vec2> s;
	ch.on_down(0, {{0, {0.20, 0.30}}});
	bool ok = false;
	for (int i = 0; i <= 20 && !ok; ++i)         // small jitter around (0.21, 0.30)
		ok = ch.on_frame(i * 33'000, {{0, {i % 2 ? 0.22 : 0.20, 0.30}}}, s);
	CHECK(ok);
	CHECK(s.count(0) && std::fabs(s[0].x - 0.21) < 0.01 && std::fabs(s[0].y - 0.30) < 1e-9);
}

TEST(calib_hold_needs_a_release_and_a_pause_between_markers) {
	GestureConfig c;  // 500 ms hold, 800 ms gap
	CalibHold ch(c);
	std::map<int, Vec2> tips{{0, {0.5, 0.5}}}, s;
	ch.on_down(0, tips);
	CHECK(ch.on_frame(500'000, tips, s));        // first marker accepted
	ch.on_down(600'000, tips);                   // still pinched, no release: ignored
	CHECK(!ch.on_frame(1'200'000, tips, s));
	ch.on_up();
	ch.on_down(1'000'000, tips);                 // released, but only 0.5 s after the last marker: ignored
	CHECK(!ch.on_frame(1'600'000, tips, s));
	ch.on_up();
	ch.on_down(1'400'000, tips);                 // released and 0.9 s later: counts
	CHECK(ch.on_frame(1'900'000, tips, s));
}

TEST(hub_calibration_ignores_stray_pinches) {
	HubFixture f("edge");
	f.hub->calibrate_start();
	Hand h = pose_hand(false, 0.5, 0.5, .95f);
	for (int i = 0; i < 6; ++i) {                // six instant pinch/release flickers
		f.hub->on_hands(hands_msg(0, {h}, motion_of({m_hand(1, 0.5, 0.5)}, {m_event("PINCH_START")})));
		f.hub->on_hands(hands_msg(0, {h}, motion_of({m_hand(1, 0.5, 0.5)}, {m_event("PINCH_END")})));
	}
	int steps = 0;
	for (auto &j : f.all) if (j.value("t", "") == "calib" && j.contains("step")) steps = std::max(steps, j["step"].get<int>());
	CHECK(steps == 0);                           // still on the first marker
	CHECK(!calib_done(f));
	CHECK(f.count("down") == 0 && f.count("up") == 0);  // and none of them became clicks
}

// ---- automatic surface calibration ---------------------------------------------------------------------------------

TEST(homography_from_json_accepts_a_usable_matrix_and_normalizes_it) {
	Homography h;
	CHECK(homography_from_json(json::array({2, 0, 0.2, 0, 2, 0.2, 0, 0, 2}), h));  // scaled by 2: same mapping
	CHECK(std::fabs(h.h[8] - 1) < 1e-12 && std::fabs(h.h[0] - 1) < 1e-12 && std::fabs(h.h[2] - 0.1) < 1e-12);
}

TEST(homography_from_json_rejects_anything_unusable) {
	Homography h;
	h.h = {7, 7, 7, 7, 7, 7, 7, 7, 7};
	CHECK(!homography_from_json(json::array({1, 0, 0, 0, 1, 0, 0, 0}), h));             // 8 numbers
	CHECK(!homography_from_json(json::array({1, 0, 0, 0, 1, 0, 0, 0, "1"}), h));        // text
	CHECK(!homography_from_json(json::array({1, 0, 0, 0, 1, 0, 0, 0, 0}), h));          // h[8] = 0
	CHECK(!homography_from_json(json::array({1, 2, 0, 2, 4, 0, 0, 0, 1}), h));          // singular (rows dependent)
	CHECK(!homography_from_json(json::array({1, 0, 0, 0, 1, 0, 0, 0, std::nan("")}), h));
	CHECK(!homography_from_json(json("nonsense"), h));
	CHECK(h.h[0] == 7);  // left untouched on failure
}

TEST(calibrated_points_beyond_the_surface_stay_on_the_screen_edge) {
	Mapper m(1000, 500);
	Homography identity;
	m.set(0, identity);
	Vec2 p = m.to_px(0, {1.3, -0.2});  // a fingertip beyond the right / top edge of the projected picture
	CHECK(std::fabs(p.x - 1000) < 1e-9 && std::fabs(p.y - 0) < 1e-9);
	Vec2 q = m.to_px(1, {1.3, -0.2});  // an uncalibrated camera is unchanged (plain scaling)
	CHECK(std::fabs(q.x - 1300) < 1e-9);
	Homography blowup;
	blowup.h = {1, 0, 0, 0, 1, 0, 1, 0, -0.5};  // perspective divide reaches zero at x = 0.5 (the "horizon")
	m.set(2, blowup);
	Vec2 r = m.to_px(2, {0.5, 0.5});
	CHECK(std::isfinite(r.x) && std::isfinite(r.y) && r.x >= 0 && r.x <= 1000 && r.y >= 0 && r.y <= 500);
}

// A HubFixture with a fake agent attached whose messages from the hub are captured.
struct AutoCalibFixture : HubFixture {
	std::vector<json> to_edge;
	bool edge_alive = true;
	AutoCalibFixture() : HubFixture("hub") {
		hub->edge_connected({{"t", "hello"}, {"device", "test"}, {"source", "picamera"}}, [this](const std::string &m) {
			if (edge_alive) to_edge.push_back(json::parse(m));
			return edge_alive;
		});
	}
	json last(const std::string &t) const {
		for (auto it = all.rbegin(); it != all.rend(); ++it) if (it->value("t", "") == t) return *it;
		return nullptr;
	}
};

static json pattern_msg(int id, const std::string &bits = "0110100110010110") {
	return {{"t", "calib_pattern"}, {"id", id}, {"show", true}, {"grid", 6},
			{"markers", json::array({{{"id", 0}, {"x0", 0.1}, {"y0", 0.1}, {"x1", 0.2}, {"y1", 0.25}, {"bits", bits}}})}};
}

// The mapping a real calibration would find: camera (0.2..0.8, 0.2..0.8) covers the whole screen.
static json zoom_h() { return json::array({1.0 / 0.6, 0, -0.2 / 0.6, 0, 1.0 / 0.6, -0.2 / 0.6, 0, 0, 1}); }

TEST(auto_calibration_needs_a_connected_agent) {
	HubFixture f("hub");
	json r = f.hub->calibrate_auto();
	CHECK(r["ok"] == false);
	CHECK(r["error"].get<std::string>().find("agent") != std::string::npos);
}

TEST(auto_calibration_asks_the_agent_with_the_display_size) {
	AutoCalibFixture f;
	json r = f.hub->calibrate_auto();
	CHECK(r["ok"] == true);
	CHECK(f.to_edge.size() >= 2);  // hello_ack, then the request
	json req = f.to_edge.back();
	CHECK(req["t"] == "calib_capture" && req["id"] == r["id"]);
	CHECK(req["screen"] == json::array({1000, 500}));
	CHECK(f.hub->status()["auto_calib"]["active"] == r["id"]);
}

TEST(auto_calibration_pattern_is_relayed_cleaned_and_only_while_calibrating) {
	AutoCalibFixture f;
	f.hub->on_calib_pattern(pattern_msg(1));
	CHECK(f.last("calib_pattern").is_null());  // nothing running: ignored
	int id = f.hub->calibrate_auto()["id"];
	json evil = pattern_msg(id);
	evil["markers"][0]["onload"] = "<script>";
	f.hub->on_calib_pattern(evil);
	json shown = f.last("calib_pattern");
	CHECK(shown["show"] == true && shown["markers"].size() == 1);
	CHECK(!shown["markers"][0].contains("onload"));  // only the known fields reach the display
	f.all.clear();
	f.hub->on_calib_pattern(pattern_msg(id, "01x0"));  // malformed bits: not shown
	CHECK(f.last("calib_pattern").is_null());
	f.hub->on_calib_pattern(pattern_msg(id + 5));  // a different request: ignored
	CHECK(f.last("calib_pattern").is_null());
}

TEST(auto_calibration_result_is_installed_saved_and_used_for_the_cursor) {
	AutoCalibFixture f;
	int id = f.hub->calibrate_auto()["id"];
	f.hub->on_calib_result({{"t", "calib_result"}, {"id", id},
							{"results", json::array({{{"cam", 0}, {"ok", true}, {"h", zoom_h()}, {"rms_px", 2.5},
													  {"quality", "good"}, {"markers", 15}, {"of", 15}}})}});
	json s = f.hub->status();
	CHECK(s["auto_calib"]["active"] == 0);
	CHECK(s["auto_calib"]["last"]["ok"] == true && s["auto_calib"]["last"]["cameras_calibrated"] == 1);
	CHECK(s["auto_calib"]["last"]["results"][0]["rms_px"] == 2.5);
	CHECK(f.last("calib_pattern")["show"] == false);  // the pattern is taken down
	CHECK(f.last("calib")["done"] == true && f.last("calib")["cameras_calibrated"] == 1);
	CHECK(std::filesystem::exists(f.dir / "calib.json"));  // survives a restart
	// A fingertip at camera (0.35, 0.65) is a quarter / three quarters across the surface.
	f.actions.clear();
	f.hub->on_hands(hands_msg(0, {pose_hand(false, 0.35, 0.65, .95f)}));
	const json *mv = f.first("move");
	CHECK(mv && std::abs((*mv)["x"].get<int>() - 250) <= 2 && std::abs((*mv)["y"].get<int>() - 375) <= 2);
}

TEST(auto_calibration_failure_keeps_the_old_mapping_and_reports_why) {
	AutoCalibFixture f;
	int id = f.hub->calibrate_auto()["id"];
	f.hub->on_calib_result({{"t", "calib_result"}, {"id", id},
							{"results", json::array({{{"cam", 0}, {"ok", false}, {"reason", "pattern not found"}}})}});
	json s = f.hub->status();
	CHECK(s["auto_calib"]["last"]["ok"] == false);
	CHECK(s["auto_calib"]["last"]["error"] == "pattern not found");
	CHECK(f.last("calib")["error"] == "pattern not found");
	CHECK(f.last("calib_pattern")["show"] == false);
	f.hub->on_hands(hands_msg(0, {pose_hand(false, 0.35, 0.65, .95f)}));
	CHECK(f.hub->status()["cameras"]["0"]["calibrated"] == false);
}

TEST(auto_calibration_rejects_a_claimed_success_with_a_broken_matrix) {
	AutoCalibFixture f;
	int id = f.hub->calibrate_auto()["id"];
	f.hub->on_calib_result({{"t", "calib_result"}, {"id", id},
							{"results", json::array({{{"cam", 0}, {"ok", true}, {"h", json::array({0, 0, 0, 0, 0, 0, 0, 0, 1})}},
													 {{"cam", "zero"}, {"ok", "yes"}}, 7})}});
	json s = f.hub->status();
	CHECK(s["auto_calib"]["last"]["ok"] == false);
	CHECK(s["auto_calib"]["last"]["cameras_calibrated"] == 0);
}

TEST(auto_calibration_ignores_stale_results_and_can_be_cancelled) {
	AutoCalibFixture f;
	int first = f.hub->calibrate_auto()["id"];
	int second = f.hub->calibrate_auto()["id"];
	CHECK(second == first + 1);
	f.hub->on_calib_result({{"t", "calib_result"}, {"id", first},
							{"results", json::array({{{"cam", 0}, {"ok", true}, {"h", zoom_h()}}})}});
	CHECK(f.hub->status()["auto_calib"]["active"] == second);  // the old answer did not end the new request
	f.hub->calibrate_cancel();
	CHECK(f.to_edge.back()["t"] == "calib_cancel");
	CHECK(f.last("calib_pattern")["show"] == false);
	CHECK(f.hub->status()["auto_calib"]["last"]["error"] == "cancelled");
}

TEST(auto_calibration_ends_cleanly_when_the_agent_disconnects) {
	AutoCalibFixture f;
	f.hub->calibrate_auto();
	f.hub->edge_closed();
	json s = f.hub->status();
	CHECK(s["auto_calib"]["active"] == 0);
	CHECK(s["auto_calib"]["last"]["ok"] == false);
	CHECK(f.last("calib_pattern")["show"] == false);
}

TEST(calibration_measured_offline_can_be_installed_and_garbage_cannot) {
	HubFixture f("hub");
	std::string err;
	CHECK(!f.hub->calibrate_set(0, json::array({1, 2, 3}), err) && !err.empty());
	CHECK(!f.hub->calibrate_set(99, zoom_h(), err));
	CHECK(f.hub->calibrate_set(0, zoom_h(), err));
	f.hub->on_hands(hands_msg(0, {pose_hand(false, 0.35, 0.65, .95f)}));
	CHECK(f.hub->status()["cameras"]["0"]["calibrated"] == true);
}

TEST(a_pattern_can_be_shown_by_hand_and_bad_ones_are_refused) {
	HubFixture f("hub");
	CHECK(f.hub->show_calib_pattern(pattern_msg(0)));
	CHECK(f.all.back()["t"] == "calib_pattern" && f.all.back()["show"] == true);
	json too_big = pattern_msg(0);
	too_big["markers"][0]["x1"] = 5.0;
	CHECK(!f.hub->show_calib_pattern(too_big));
	CHECK(f.hub->show_calib_pattern({{"show", false}}));
	CHECK(f.all.back()["show"] == false);
}

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  for (auto& t : tests()) {
    int before = g_fail;
    t.f();
    std::printf("%s %s\n", g_fail == before ? "ok  " : "FAIL", t.n);
  }
  std::printf("%d checks, %d failed\n", g_run, g_fail);
  return g_fail ? 1 : 0;
}

// ---- click steadier: pinch drift must not move the click (the fingertip slides while the fingers close) ----------

static Gesture gst(const char *k, double x, double y, int64_t ms) { return Gesture{k, x, y, "", ms * 1000}; }

TEST(click_steady_presses_where_the_cursor_was_before_the_fingers_closed) {
	GestureConfig c;  // 150 ms rewind
	ClickSteady cs(c);
	std::vector<Gesture> in;
	for (int i = 0; i <= 10; ++i) in.push_back(gst("move", 500, 300, i * 33));      // resting on the button
	in.push_back(gst("move", 520, 330, 363));                                       // fingers closing: tip drifts
	in.push_back(gst("move", 540, 350, 396));
	in.push_back(gst("down", 540, 350, 396));
	auto out = cs.filter(in);
	CHECK(out.back().kind == "down" && out.back().x == 500 && out.back().y == 300);
}

TEST(click_steady_holds_the_cursor_while_pinched_and_releases_on_the_press_spot) {
	GestureConfig c;
	ClickSteady cs(c);
	cs.filter({gst("move", 500, 300, 0), gst("down", 500, 300, 200)});
	auto out = cs.filter({gst("move", 530, 320, 233), gst("up", 540, 330, 266)});   // small wobble, then release
	CHECK(out.size() == 1 && out[0].kind == "up" && out[0].x == 500 && out[0].y == 300);
}

TEST(click_steady_turns_a_long_pinched_move_into_a_drag) {
	GestureConfig c;  // 250 px drag threshold
	ClickSteady cs(c);
	cs.filter({gst("move", 500, 300, 0), gst("down", 500, 300, 200)});
	auto out = cs.filter({gst("move", 900, 300, 233), gst("up", 920, 300, 266)});
	CHECK(out.size() == 2 && out[0].kind == "move" && out[0].x == 900);
	CHECK(out[1].kind == "up" && out[1].x == 920);
	out = cs.filter({gst("move", 1000, 300, 300)});                                    // released: moves pass freely again
	CHECK(out.size() == 1 && out[0].x == 1000);
}

TEST(click_steady_with_no_rewind_changes_nothing_but_the_hold) {
	GestureConfig c;
	c.click_rewind_ms = 0;
	ClickSteady cs(c);
	auto out = cs.filter({gst("move", 500, 300, 0), gst("move", 540, 350, 200), gst("down", 540, 350, 200)});
	CHECK(out.back().x == 540 && out.back().y == 350);
}

// ---- camera view: live preview, coverage of the projected screen, the panel toggle ----------------------------

// Camera sees only the bottom half of the screen: camera (x, y) -> screen (x, 0.5 + 0.5 y).
static Homography bottom_half() { Homography h; h.h = {1, 0, 0, 0, 0.5, 0.5, 0, 0, 1}; return h; }

TEST(inverse_homography_undoes_the_mapping) {
	Homography h;
	h.h = {0.7770826, -0.1030116, 0.1640197, 0.1745528, 0.7216319, 0.3096977, -0.0061672, -0.0995811, 1.0};
	Homography inv;
	CHECK(invert_homography(h, inv));
	for (Vec2 p : {Vec2{0.1, 0.2}, Vec2{0.9, 0.7}, Vec2{0.5, 0.5}}) {
		Vec2 q = inv.apply(h.apply(p));
		CHECK(std::fabs(q.x - p.x) < 1e-9 && std::fabs(q.y - p.y) < 1e-9);
	}
	Homography singular;
	singular.h = {1, 2, 3, 2, 4, 6, 0, 0, 1};
	CHECK(!invert_homography(singular, inv));
}

TEST(coverage_of_a_camera_that_sees_everything) {
	Homography zoom;  // camera 0.2..0.8 covers the whole screen
	zoom.h = {1.0 / 0.6, 0, -0.2 / 0.6, 0, 1.0 / 0.6, -0.2 / 0.6, 0, 0, 1};
	ViewCoverage v = view_coverage(zoom);
	CHECK(v.screen_seen > 0.999);
	for (double e : v.edges) CHECK(e > 0.999);
	CHECK(v.corners[0] && std::fabs(v.corners[0]->x - 0.2) < 1e-9 && std::fabs(v.corners[0]->y - 0.2) < 1e-9);
	CHECK(v.corners[2] && std::fabs(v.corners[2]->x - 0.8) < 1e-9 && std::fabs(v.corners[2]->y - 0.8) < 1e-9);
	CHECK(coverage_summary(v) == "camera sees 100% of the screen; all edges visible");
}

TEST(coverage_reports_an_unseen_top_edge_and_puts_the_corners_outside_the_image) {
	ViewCoverage v = view_coverage(bottom_half());
	CHECK(std::fabs(v.screen_seen - 0.5) < 0.02);
	CHECK(v.edges[0] < 0.01 && v.edges[2] > 0.99);                // top unseen, bottom seen
	CHECK(v.edges[1] > 0.45 && v.edges[1] < 0.55);                // right edge: its lower half
	CHECK(v.corners[0] && std::fabs(v.corners[0]->y + 1) < 1e-9);  // screen top-left is above the camera image
	CHECK(v.corner_seen[0] < 0.01 && v.corner_seen[1] < 0.01);    // top corners: a good place for the panel
	CHECK(v.corner_seen[2] > 0.99 && v.corner_seen[3] > 0.99);
	std::string s = coverage_summary(v);
	CHECK(s.find("sees 50%") != std::string::npos);
	CHECK(s.find("not visible: top edge") != std::string::npos);
	CHECK(s.find("partly visible: right, left edges") != std::string::npos);
}

TEST(preview_frames_are_kept_in_memory_but_never_recorded) {
	AutoCalibFixture f;
	CHECK(f.hub->camera_jpeg(0) == nullptr);
	const uint8_t a[] = {0xff, 0xd8, 1, 2}, b[] = {0xff, 0xd8, 3};
	f.hub->on_preview(0, a, sizeof a);
	f.hub->on_preview(0, b, sizeof b);  // the newest replaces the older one
	auto img = f.hub->camera_jpeg(0);
	CHECK(img && *img == std::string("\xff\xd8\x03", 3));
	CHECK(f.hub->camera_jpeg(1) == nullptr);
	json s = f.hub->status();
	CHECK(s["preview_frames"] == 2 && s["jpeg_frames"] == 0);
	CHECK(f.hub->camera_info()["cams"]["0"]["preview"]["bytes"] == 3);
	f.hub->edge_closed();  // the agent left: no stale picture is served as if it were live
	CHECK(f.hub->camera_jpeg(0) == nullptr);
}

TEST(camera_info_describes_the_calibrated_view) {
	HubFixture f("hub");
	CHECK(f.hub->camera_info()["cams"].empty());
	std::string err;
	CHECK(f.hub->calibrate_set(0, json(bottom_half().h), err));
	json c = f.hub->camera_info()["cams"]["0"];
	CHECK(c["calibrated"] == true && c["h"].size() == 9 && c["h_inv"].size() == 9);
	CHECK(c["corners"].size() == 4 && std::fabs(c["corners"][0][1].get<double>() + 1) < 1e-9);
	CHECK(c["edges"]["top"].get<double>() < 0.01 && c["edges"]["bottom"].get<double>() > 0.99);
	CHECK(c["corner_seen"]["tl"].get<double>() < 0.01 && c["corner_seen"]["br"].get<double>() > 0.99);
	CHECK(c["summary"].get<std::string>().find("50%") != std::string::npos);
	CHECK(f.hub->camera_info()["screen"] == json::array({1000, 500}));
}

TEST(camera_view_toggle_reaches_the_displays_and_new_pages) {
	HubFixture f("hub");
	CHECK(f.hub->set_camera_view(json::object()) == true);  // no "show": toggle
	CHECK(f.all.back()["t"] == "camera_view" && f.all.back()["show"] == true);
	CHECK(f.hub->set_camera_view({{"show", true}}) == true);
	CHECK(f.hub->set_camera_view(json::object()) == false);
	CHECK(f.hub->set_camera_view({{"show", "yes"}}) == true);  // not a boolean: treated as a toggle
	std::vector<json> got;  // a page that (re)loads is told the current state
	f.hub->add_display([&got](const std::string &m) { got.push_back(json::parse(m)); return true; });
	bool told = false;
	for (auto &m : got) told = told || (m["t"] == "camera_view" && m["show"] == true);
	CHECK(told);
	CHECK(f.hub->status()["camera_view"] == true);
}

// ============================================================================================
// Slides mode (runtime switch, deck presenting) and the Slides app's link conversion (slides.hpp)
// ============================================================================================

// A hub in "edge" mode with a fake agent; `os_pointer` = the agent drives real touches / mouse events.
struct SlidesFixture : HubFixture {
	std::vector<json> to_edge;
	explicit SlidesFixture(bool os_pointer = false, bool agent_slides = false) : HubFixture("edge") { connect(os_pointer, agent_slides); }
	void connect(bool os_pointer, bool agent_slides) {
		json hello = {{"t", "hello"}, {"device", "test"}, {"source", "picamera"}, {"os_pointer", os_pointer}};
		if (agent_slides) hello["slides"] = true;
		hub->edge_connected(hello, [this](const std::string &m) { to_edge.push_back(json::parse(m)); return true; });
	}
	std::vector<json> edge_of(const std::string &t) const {
		std::vector<json> v;
		for (auto &m : to_edge) if (m.value("t", "") == t) v.push_back(m);
		return v;
	}
	json last_display(const std::string &t) const {
		for (auto it = all.rbegin(); it != all.rend(); ++it) if (it->value("t", "") == t) return *it;
		return nullptr;
	}
	void event(const char *e, double x = 0.5) { hub->on_hands(hands_msg(0, {pose_hand(false, x, 0.5, .95f)}, motion_of({m_hand(1, x, 0.5)}, {m_event(e)}))); }
	void move(double x) { hub->on_hands(hands_msg(0, {pose_hand(false, x, 0.5, .95f)}, motion_of({m_hand(1, x, 0.5)}))); }
};

TEST(slides_mode_is_off_by_default_and_the_agent_is_told_on_connect) {
	SlidesFixture f;
	CHECK(f.hub->status()["slides"]["on"] == false);
	auto s = f.edge_of("slides");
	CHECK(s.size() == 1 && s[0]["on"] == false);           // the agent learns the hub's setting right after hello_ack
	CHECK(f.last_display("slides")["on"] == false);         // a display learns it when it connects
}

TEST(slides_mode_switches_at_runtime_and_tells_agent_and_displays) {
	SlidesFixture f;
	json st = f.hub->set_slides({{"on", true}});
	CHECK(st["on"] == true && st["auto"] == false && st["presenting"] == false);
	CHECK(f.edge_of("slides").back()["on"] == true);
	CHECK(f.last_display("slides")["on"] == true);
	CHECK(f.hub->status()["slides"]["on"] == true);
	size_t n = f.edge_of("slides").size();
	f.hub->set_slides({{"on", true}});                      // no change: nothing re-sent
	CHECK(f.edge_of("slides").size() == n);
	f.hub->set_slides({{"on", false}});
	CHECK(f.edge_of("slides").back()["on"] == false && f.hub->status()["slides"]["on"] == false);
	f.hub->set_slides({{"on", "yes"}});                     // not a boolean: ignored
	CHECK(f.hub->status()["slides"]["on"] == false);
}

TEST(slides_mode_forwards_only_swipes_to_the_agent) {
	SlidesFixture f;                                        // an agent WITHOUT os_pointer: normally gets no actions
	f.event("SWIPE_RIGHT");
	CHECK(f.edge_of("action").empty());
	f.hub->set_slides({{"on", true}});
	f.move(0.3);
	f.event("PINCH_START", 0.3);
	f.event("PINCH_END", 0.3);
	f.event("SWIPE_RIGHT", 0.3);
	auto acts = f.edge_of("action");
	CHECK(acts.size() == 1 && acts[0]["kind"] == "swipe" && acts[0]["detail"] == "right");
	CHECK(f.count("down") == 1 && f.count("swipe") == 2);   // not presenting a deck: the display still gets everything
}

TEST(slides_mode_lets_the_display_click_when_the_agent_normally_touches) {
	SlidesFixture f(true);                                  // agent with a touchscreen / OS pointer
	f.event("PINCH_START");
	CHECK(f.first("down") && f.first("down")->value("os", false) == true);  // normal: the touch clicks, not the page
	f.event("PINCH_END");
	f.hub->set_slides({{"on", true}});
	size_t sent = f.to_edge.size();
	f.actions.clear();
	f.event("PINCH_START");
	CHECK(f.first("down") && !f.first("down")->contains("os"));  // the agent only presses arrows now: the page clicks
	CHECK(f.to_edge.size() == sent);                        // and the pinch is not sent to the agent
}

TEST(a_shown_deck_turns_slides_on_hides_the_cursor_and_drops_pinches) {
	SlidesFixture f;
	json st = f.hub->set_slides({{"deck", true}});
	CHECK(st["on"] == true && st["deck"] == true && st["auto"] == true && st["presenting"] == true);
	CHECK(f.last_display("slides")["deck"] == true);
	CHECK(!f.actions.empty() && f.actions.back()["kind"] == "hide");  // cursor taken off the slides
	f.actions.clear();
	f.move(0.2);
	f.move(0.7);
	f.event("PINCH_START", 0.7);
	f.event("PINCH_END", 0.7);
	f.event("ZOOM_IN", 0.7);
	CHECK(f.count("move") == 0 && f.count("down") == 0 && f.count("up") == 0 && f.count("zoom") == 0);
	CHECK(f.hub->status()["slides"]["suppressed"].get<int>() >= 3);
	f.event("SWIPE_LEFT", 0.7);
	CHECK(f.count("swipe") == 1);
	CHECK(f.edge_of("action").size() == 1 && f.edge_of("action")[0]["detail"] == "left");
}

TEST(leaving_the_deck_switches_off_what_the_deck_switched_on) {
	SlidesFixture f;
	f.hub->set_slides({{"deck", true}});
	f.hub->set_slides({{"deck", false}});
	CHECK(f.hub->status()["slides"]["on"] == false);
	f.hub->set_slides({{"deck", true}});
	f.hub->home();                                          // any app change (home gesture, Home button, launch) ends the deck
	json s = f.hub->status()["slides"];
	CHECK(s["on"] == false && s["deck"] == false);
	CHECK(f.edge_of("slides").back()["on"] == false);
	f.actions.clear();
	f.move(0.3);
	CHECK(f.count("move") == 1);                            // the cursor is back
}

TEST(a_manual_slides_switch_survives_the_deck) {
	SlidesFixture f;
	f.hub->set_slides({{"on", true}});
	f.hub->set_slides({{"deck", true}});
	CHECK(f.hub->status()["slides"]["auto"] == false);
	f.hub->home();
	json s = f.hub->status()["slides"];
	CHECK(s["on"] == true && s["deck"] == false && s["presenting"] == false);
	// Switching it off by hand while a deck is shown brings the cursor back.
	f.hub->set_slides({{"deck", true}});
	f.hub->set_slides({{"on", false}});
	f.actions.clear();
	f.move(0.3);
	CHECK(f.count("move") == 1);
}

TEST(the_open_palm_home_gesture_still_leaves_a_deck) {
	SlidesFixture f;
	CHECK(f.hub->launch("/apps/slides.html"));
	f.hub->set_slides({{"deck", true}});
	Hand palm = pose_hand(true, 0.5, 0.5, .95f);
	auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(1250);
	while (std::chrono::steady_clock::now() < end) {
		f.hub->on_hands(hands_msg(0, {palm}, motion_of({m_hand(1, 0.5, 0.5)})));
		std::this_thread::sleep_for(std::chrono::milliseconds(33));
	}
	CHECK(f.count("home") == 1);
	json s = f.hub->status();
	CHECK(s["app"] == "launcher" && s["slides"]["on"] == false);
}

TEST(an_agent_started_with_slides_switches_slides_mode_on) {
	SlidesFixture f(false, true);
	CHECK(f.hub->status()["slides"]["on"] == true);
	CHECK(f.edge_of("slides").back()["on"] == true);
	f.hub->set_slides({{"on", false}});
	f.hub->edge_closed();
	f.to_edge.clear();
	f.connect(false, false);                                // reconnecting without it keeps the hub's choice (off)
	CHECK(f.hub->status()["slides"]["on"] == false && f.edge_of("slides").back()["on"] == false);
	f.hub->set_slides({{"on", true}});
	f.hub->edge_closed();
	f.to_edge.clear();
	f.connect(false, false);                                // ...and on: the agent is switched on again
	CHECK(f.edge_of("slides").back()["on"] == true);
}

TEST(the_agents_slides_report_is_kept_cleaned_for_the_status_page) {
	SlidesFixture f;
	f.hub->set_slides({{"on", true}});
	CHECK(f.hub->status()["slides"]["agent"].is_null());   // waiting for the agent
	f.hub->on_slides_state({{"t", "slides_state"}, {"on", true}, {"ok", true}, {"keys", "wtype"}, {"evil", 1}});
	json a = f.hub->status()["slides"]["agent"];
	CHECK(a["ok"] == true && a["keys"] == "wtype" && !a.contains("evil"));
	f.hub->on_slides_state({{"t", "slides_state"}, {"on", 5}, {"error", std::string(1000, 'x')}});
	a = f.hub->status()["slides"]["agent"];
	CHECK(a["on"] == false && a["ok"] == false && a["error"].get<std::string>().size() == 300);
}

// ---- link conversion ----

TEST(google_slides_links_become_the_embed_player) {
	const std::string want = "https://docs.google.com/presentation/d/1AbCdEfGhIjKlMnOp_-QrStUvWx/embed?start=false&loop=false&delayms=60000";
	for (const char *in : {"https://docs.google.com/presentation/d/1AbCdEfGhIjKlMnOp_-QrStUvWx/edit?usp=sharing",
						   "https://docs.google.com/presentation/d/1AbCdEfGhIjKlMnOp_-QrStUvWx/edit",
						   "  https://docs.google.com/presentation/d/1AbCdEfGhIjKlMnOp_-QrStUvWx/present?usp=sharing \n",
						   "https://docs.google.com/presentation/d/1AbCdEfGhIjKlMnOp_-QrStUvWx/view",
						   "https://docs.google.com/presentation/d/1AbCdEfGhIjKlMnOp_-QrStUvWx/preview",
						   "https://docs.google.com/presentation/d/1AbCdEfGhIjKlMnOp_-QrStUvWx/",
						   "https://docs.google.com/presentation/d/1AbCdEfGhIjKlMnOp_-QrStUvWx",
						   "docs.google.com/presentation/d/1AbCdEfGhIjKlMnOp_-QrStUvWx/edit",
						   "https://docs.google.com/presentation/u/1/d/1AbCdEfGhIjKlMnOp_-QrStUvWx/edit",
						   "https://docs.google.com/a/school.edu/presentation/d/1AbCdEfGhIjKlMnOp_-QrStUvWx/edit",
						   "https://docs.google.com/presentation/d/1AbCdEfGhIjKlMnOp_-QrStUvWx/embed?start=true&loop=true"}) {
		SlidesLink l = slides_link(in);
		CHECK(l.ok && l.kind == "google_slides");
		CHECK(l.url == want);
		if (l.url != want) std::printf("    got %s for %s\n", l.url.c_str(), in);
	}
	SlidesLink at = slides_link("https://docs.google.com/presentation/d/1AbCdEfGhIjKlMnOp_-QrStUvWx/edit#slide=id.g12ab_0_5");
	CHECK(at.url == want + "&slide=id.g12ab_0_5");          // starts on the slide that was open
	CHECK(!at.note.empty());                                // advice: share publicly / publish
}

TEST(published_google_slides_use_the_published_embed) {
	SlidesLink l = slides_link("https://docs.google.com/presentation/d/e/2PACX-1vQabcdefghijklmnop/pub?start=false&loop=false&delayms=3000");
	CHECK(l.ok && l.kind == "google_slides_published");
	CHECK(l.url == "https://docs.google.com/presentation/d/e/2PACX-1vQabcdefghijklmnop/embed?start=false&loop=false&delayms=60000");
	SlidesLink code = slides_link("<iframe src=\"https://docs.google.com/presentation/d/e/2PACX-1vQabcdefghijklmnop/embed?start=false&amp;loop=false\" frameborder=\"0\" width=\"960\" height=\"569\" allowfullscreen=\"true\"></iframe>");
	CHECK(code.ok && code.kind == "google_slides_published" && code.url == l.url);  // a pasted embed code works too
}

TEST(google_drive_files_use_the_drive_preview) {
	CHECK(slides_link("https://drive.google.com/file/d/1ZyXwVuTsRqPoNmLk/view?usp=sharing").url == "https://drive.google.com/file/d/1ZyXwVuTsRqPoNmLk/preview");
	CHECK(slides_link("https://drive.google.com/open?id=1ZyXwVuTsRqPoNmLk").url == "https://drive.google.com/file/d/1ZyXwVuTsRqPoNmLk/preview");
}

TEST(onedrive_and_sharepoint_links_become_embed_links) {
	SlidesLink v = slides_link("https://onedrive.live.com/view.aspx?resid=ABC123!456&authkey=!XyZ&cid=99");
	CHECK(v.ok && v.kind == "onedrive" && v.url == "https://onedrive.live.com/embed?resid=ABC123!456&authkey=!XyZ&em=2");
	CHECK(slides_link("https://onedrive.live.com/redir?resid=ABC123!456&authkey=!XyZ&ithint=file%2cpptx").url ==
		  "https://onedrive.live.com/embed?resid=ABC123!456&authkey=!XyZ&em=2");
	SlidesLink e = slides_link("<iframe src=\"https://onedrive.live.com/embed?resid=ABC123%21456&amp;authkey=%21XyZ&amp;em=2&amp;wdAr=1.77\" width=\"962px\"></iframe>");
	CHECK(e.kind == "onedrive_embed" && e.url == "https://onedrive.live.com/embed?resid=ABC123%21456&authkey=%21XyZ&em=2&wdAr=1.77");
	SlidesLink sp = slides_link("https://contoso.sharepoint.com/sites/team/_layouts/15/Doc.aspx?sourcedoc=%7BAB-12%7D&file=Talk.pptx&action=edit&mobileredirect=true");
	CHECK(sp.kind == "sharepoint");
	CHECK(sp.url == "https://contoso.sharepoint.com/sites/team/_layouts/15/Doc.aspx?sourcedoc=%7BAB-12%7D&file=Talk.pptx&action=embedview&mobileredirect=true");
	CHECK(slides_link("https://contoso-my.sharepoint.com/personal/x/_layouts/15/doc.aspx?sourcedoc={1}").url.find("action=embedview") != std::string::npos);
	CHECK(slides_link("https://1drv.ms/p/s!AbCdEf").kind == "short_link");
	CHECK(slides_link("https://contoso.sharepoint.com/:p:/g/personal/x/EaBcD?e=1").kind == "short_link");
}

TEST(office_files_and_pdfs_on_the_web) {
	CHECK(!slides_link("https://example.org/talks/My Talk.pptx").ok);  // a raw space: not a usable link
	SlidesLink p = slides_link("https://example.org/talks/talk%201.PPTX");
	CHECK(p.kind == "office_file" && p.url == "https://view.officeapps.live.com/op/embed.aspx?src=https%3A%2F%2Fexample.org%2Ftalks%2Ftalk%25201.PPTX");
	CHECK(slides_link("https://view.officeapps.live.com/op/view.aspx?src=https%3A%2F%2Fx.org%2Fa.pptx").url ==
		  "https://view.officeapps.live.com/op/embed.aspx?src=https%3A%2F%2Fx.org%2Fa.pptx");
	SlidesLink pdf = slides_link("https://example.org/slides.pdf#page=3");
	CHECK(pdf.kind == "pdf" && pdf.url == "https://example.org/slides.pdf#zoom=page-fit&pagemode=none");
	SlidesLink local = slides_link("/decks/talk.pdf");
	CHECK(local.ok && local.kind == "local_pdf" && local.url == "/decks/talk.pdf#zoom=page-fit&pagemode=none");
}

TEST(bad_and_unknown_links) {
	for (const char *in : {"", "   ", "javascript:alert(1)", "file:///etc/passwd", "data:text/html,hi", "hello world", "<iframe width=3>"})
		CHECK(!slides_link(in).ok);
	SlidesLink w = slides_link("https://example.org/deck");
	CHECK(w.ok && w.kind == "web" && w.url == "https://example.org/deck" && !w.note.empty());
}

TEST(frame_refusal_reads_x_frame_options_and_csp) {
	using H = std::map<std::string, std::string>;
	CHECK(frame_refusal(H{}).empty());
	CHECK(!frame_refusal(H{{"x-frame-options", "SAMEORIGIN"}}).empty());
	CHECK(!frame_refusal(H{{"x-frame-options", "DENY"}}).empty());
	CHECK(frame_refusal(H{{"x-frame-options", "ALLOW-FROM https://x.org"}}).empty());  // obsolete: browsers ignore it
	CHECK(!frame_refusal(H{{"content-security-policy", "default-src 'self'; frame-ancestors 'self' https://*.google.com"}}).empty());
	CHECK(!frame_refusal(H{{"content-security-policy", "frame-ancestors 'none'"}}).empty());
	CHECK(frame_refusal(H{{"content-security-policy", "script-src 'self'; frame-ancestors *"}}).empty());
	// CSP frame-ancestors wins over X-Frame-Options; a policy without frame-ancestors leaves X-Frame-Options in charge.
	CHECK(frame_refusal(H{{"content-security-policy", "frame-ancestors *"}, {"x-frame-options", "DENY"}}).empty());
	CHECK(!frame_refusal(H{{"content-security-policy", "script-src 'self'"}, {"x-frame-options", "DENY"}}).empty());
	CHECK(!frame_refusal(H{{"content-security-policy", "frame-ancestors *, frame-ancestors 'self'"}}).empty());  // every policy applies
	CHECK(!frame_refusal(H{{"content-disposition", "attachment; filename=a.pdf"}}).empty());
}

// A fake web: url -> (status, headers).
struct FakeWeb {
	std::map<std::string, std::pair<int, std::map<std::string, std::string>>> pages;
	std::vector<std::string> asked;
	HeaderFetcher fetcher() {
		return [this](const std::string &url, int &status, std::map<std::string, std::string> &h, std::string &err) {
			asked.push_back(url);
			auto it = pages.find(url);
			if (it == pages.end()) { err = "no route to host"; return false; }
			status = it->second.first;
			h = it->second.second;
			return true;
		};
	}
};

TEST(slides_resolve_checks_the_deck_and_explains_refusals) {
	FakeWeb web;
	auto f = web.fetcher();
	const std::string embed = "https://docs.google.com/presentation/d/1AbCdEfGhIjKlMnOp/embed?start=false&loop=false&delayms=60000";
	web.pages[embed] = {200, {{"content-type", "text/html"}}};
	json r = slides_resolve("https://docs.google.com/presentation/d/1AbCdEfGhIjKlMnOp/edit", &f);
	CHECK(r["ok"] == true && r["url"] == embed);
	CHECK(r["check"]["done"] == true && r["check"]["frameable"] == true);
	// A private deck: Google redirects to its sign-in page.
	web.pages[embed] = {302, {{"location", "https://accounts.google.com/ServiceLogin?continue=x"}}};
	r = slides_resolve("https://docs.google.com/presentation/d/1AbCdEfGhIjKlMnOp/edit", &f);
	CHECK(r["check"]["frameable"] == false && r["check"]["reason"].get<std::string>().find("sign-in") != std::string::npos);
	// A site that forbids framing.
	web.pages["https://example.org/deck"] = {200, {{"x-frame-options", "SAMEORIGIN"}}};
	r = slides_resolve("https://example.org/deck", &f);
	CHECK(r["check"]["frameable"] == false && r["check"]["reason"].get<std::string>().find("X-Frame-Options") != std::string::npos);
	// A missing deck.
	web.pages["https://example.org/gone.pdf#zoom=page-fit&pagemode=none"] = {404, {}};
	web.pages["https://example.org/gone.pdf"] = {404, {}};
	r = slides_resolve("https://example.org/gone.pdf", &f);
	CHECK(r["check"]["frameable"] == false && r["check"]["status"] == 404);
	// Offline: the conversion still works, the check says it could not run.
	r = slides_resolve("https://nowhere.example/x.pdf", &f);
	CHECK(r["ok"] == true && r["check"]["done"] == false && r["check"].contains("error"));
	// No fetcher: no network at all.
	size_t asked = web.asked.size();
	r = slides_resolve("https://example.org/deck", nullptr);
	CHECK(r["check"]["done"] == false && web.asked.size() == asked);
	CHECK(slides_resolve("/decks/a.pdf", &f)["check"]["done"] == false);  // our own files are not fetched
}

TEST(slides_resolve_follows_a_short_onedrive_link_to_its_embed_form) {
	FakeWeb web;
	auto f = web.fetcher();
	web.pages["https://1drv.ms/p/s!AbCd"] = {301, {{"location", "https://onedrive.live.com/redir?resid=AA!1&authkey=!K&ithint=file%2cpptx"}}};
	web.pages["https://onedrive.live.com/redir?resid=AA!1&authkey=!K&ithint=file%2cpptx"] = {302, {{"location", "/view.aspx?resid=AA!1&authkey=!K"}}};
	web.pages["https://onedrive.live.com/view.aspx?resid=AA!1&authkey=!K"] = {200, {{"x-frame-options", "DENY"}}};
	web.pages["https://onedrive.live.com/embed?resid=AA!1&authkey=!K&em=2"] = {200, {}};
	json r = slides_resolve("https://1drv.ms/p/s!AbCd", &f);
	CHECK(r["kind"] == "onedrive" && r["url"] == "https://onedrive.live.com/embed?resid=AA!1&authkey=!K&em=2");
	CHECK(r["check"]["frameable"] == true && r["resolved_from"] == "https://1drv.ms/p/s!AbCd");
	// A redirect loop ends with a clear reason.
	web.pages["https://loop.example/a"] = {302, {{"location", "https://loop.example/a"}}};
	r = slides_resolve("https://loop.example/a", &f);
	CHECK(r["check"]["frameable"] == false);
}
