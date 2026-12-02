// hub.hpp
// ---------------------------------------------------------------------------
// WHAT THIS FILE DECLARES
//   The Hub: the coordinator that ties everything together. It receives parsed messages from the
//   server, runs them through the pipeline
//        hand data -> fuse cameras -> recognize gestures -> actions
//   and then pushes the actions to the display page(s). It also owns:
//     - calibration (camera -> projector mapping),
//     - which app is on screen,
//     - recording (via storage.hpp),
//     - live metrics for the status page.
//   It does NOT do any networking itself: the server gives it messages and "sender" callbacks.
// ---------------------------------------------------------------------------
#pragma once
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "gesture.hpp"
#include "storage.hpp"

namespace ips
{

	// One app that can be shown on the projector (an entry in config.json "apps").
	struct AppDef
	{
		std::string id, name, url;
		bool needs_internet = false;
	};

	// Everything read from config.json (each field has a built-in default).
	struct Config
	{
		int port = 8080;
		std::string bind = "127.0.0.1"; // network interface to listen on: this computer only (use 0.0.0.0 to let a separate Pi connect)
		std::string ui_dir = "ui";					// folder with the display page and apps
		std::string db_path = "data/ips.db";		// SQLite catalog
		std::string blob_uri = "file:./data/blobs"; // where files (video, recordings) are stored
		std::string calib_path = "data/calibration.json";
		int screen_w = 1920, screen_h = 1080;				 // projector size until the display page reports its own
		bool record_landmarks = true, record_frames = false; // camera frames are OFF by default (privacy, size)
		GestureConfig gesture;
		std::string gesture_source = "hub"; // who decides gestures: "hub" (our C++ rules) or "edge" (Johnny's engine, run on the Pi)
		std::vector<AppDef> apps;
		std::string launcher_url = "/apps/launcher.html";
		std::string decks_dir = "data/decks"; // PDF presentations served at /decks/... for the Slides app
		static Config load(const std::string &path); // read config.json
	};

	// A "sender" pushes one text message to one connected peer; it returns false once that peer is gone.
	using Sender = std::function<bool(const std::string &)>;

	class Hub
	{
	public:
		explicit Hub(Config cfg);
		~Hub();

		// --- connections (called by the server) ---
		int add_display(Sender s); // a projected page connected; returns its id
		void remove_display(int id);
		void edge_connected(const json &hello, Sender s); // the Pi agent said hello: start a recording session
		void edge_closed();								  // the Pi agent disconnected: finish the recording

		// --- data in (called from the Pi connection's thread) ---
		void on_hands(const json &msg);						   // one camera's hand landmarks for one frame
		void on_frame(int cam, const uint8_t *jpeg, size_t n); // one camera JPEG (stored if enabled)
		void on_preview(int cam, const uint8_t *jpeg, size_t n); // small live preview JPEG: kept in memory, never recorded

		// --- control (called from HTTP handlers, i.e. the command-line tool) ---
		bool launch(const std::string &app_or_url); // switch the displayed app
		void home();								// back to the launcher
		void calibrate_start();						// show 4 markers and learn from the next 4 pinches
		void calibrate_reset();						// forget calibration
		// Automatic surface calibration (no hand needed): ask the agent to show a marker pattern and measure it with
		// the camera. Returns {"ok": true, "id": n}, or {"ok": false, "error": ...} when no agent is connected.
		json calibrate_auto();
		void calibrate_cancel();												 // give up a running automatic calibration
		bool calibrate_set(int cam, const json &h, std::string &error);		 // install a homography measured elsewhere
		bool show_calib_pattern(const json &msg);							 // relay a (validated) pattern to the displays
		void on_calib_pattern(const json &msg);								 // agent: show / hide the pattern
		void on_calib_result(const json &msg);								 // agent: the measured homographies
		void set_display_size(int w, int h);		// the display page reports its pixel size
		void set_brightness(double b);				// dim the projected image (0..1)
		// Camera view panel on the projected page: {"show": true|false}, or {} to toggle. Returns the new state.
		bool set_camera_view(const json &msg);
		// Slides mode (see docs/RUNBOOK.md "Slides mode"): while it is on, left / right swipes become arrow-key presses
		// on the Pi (the agent's SlidePointer). `req` may hold "on" (the manual switch) and / or "deck" (the Slides app
		// says a deck is / is no longer on screen; a deck turns slides mode on by itself and off again when it goes).
		// Returns the new state, as in /api/status "slides".
		json set_slides(const json &req);
		void on_slides_state(const json &msg); // agent: what its keyboard output did with the last switch
		void shutdown();							// flush recordings before exit

		// --- queries ---
		json status();			// live numbers for the status page
		json apps_json() const; // list of configured apps
		// Camera view: the newest preview JPEG of a camera (nullptr if none in the last few seconds), and what the
		// page needs to draw the projected screen's outline on it (GET /api/camera, see docs/PROTOCOL.md).
		std::shared_ptr<const std::string> camera_jpeg(int cam);
		json camera_info();
		Catalog &catalog() { return *catalog_; }
		void note_bad_message(); // count a message the server received but could not understand
		const Config &config() const { return cfg_; }

	private:
		void handle_gesture(const Gesture &g, int64_t t_us); // turn one gesture into actions / calibration steps
		void broadcast(const json &j);						 // send a message to every display page
		void send_edge(const json &j);						 // send a message to the Pi agent
		void save_calibration();
		void calib_record(const std::map<int, Vec2> &sample); // store one marker's fingertip; solve after the 4th
		void content_locked(const std::string &url);		// switch app (caller already holds the lock)
		void apply_slides_locked(bool on, bool deck, bool automatic); // change slides mode and tell the agent + displays
		json slides_json_locked() const;
		bool presenting_locked() const { return slides_on_ && slides_deck_; } // a deck is shown: no cursor, no clicks
		static double pct(std::vector<double> v, double p); // percentile helper for latency stats

		Config cfg_;
		std::mutex m_;								// ONE lock guards all the state below
		Mapper mapper_;								// camera -> projector mapping
		Fuser fuser_;								// merges the cameras
		RuleRecognizer rec_;						// the (default example) gesture detector
		EdgeAdapter edge_adapter_; // converts Johnny's motion-engine output (from the Pi) into gestures
		int edge_cam_ = -1;        // the one camera whose motion data edge mode follows (the first to send it)
		std::unique_ptr<IBlobStore> blobs_;			// where files are written
		std::unique_ptr<Catalog> catalog_;			// SQLite index of those files
		std::unique_ptr<SessionRecorder> recorder_; // active only while a Pi is connected

		std::map<int, Sender> displays_; // connected projected pages
		int next_display_ = 1;
		Sender edge_;				   // the connected Pi agent (empty if none)
		bool edge_os_pointer_ = false; // did the agent ask for real mouse events too?
		std::string edge_device_;

		std::string current_url_, current_app_; // what is on screen right now
		double brightness_ = 1.0;

		// slides mode: swipes -> arrow keys (on), a deck is on screen in the Slides app (deck), and whether the deck
		// switched it on (auto: then leaving the deck switches it off again; the manual switch never does that)
		bool slides_on_ = false, slides_deck_ = false, slides_auto_ = false;
		json slides_agent_ = nullptr; // the agent's last "slides_state" report
		uint64_t slides_suppressed_ = 0; // cursor moves / pinches dropped while a deck was shown

		// calibration state: which marker we are on, and the fingertip samples collected so far
		int calib_step_ = -1;							 // -1 = not calibrating
		std::vector<std::map<int, Vec2>> calib_samples_; // per step: camera -> raw fingertip
		ClickSteady click_steady_;						 // pinch-drift fix applied to the acting engine's gestures
		CalibHold calib_hold_;							 // only a held, still pinch counts as a marker press
		// automatic surface calibration: the running request (0 = none) and the outcome of the last one
		int auto_calib_seq_ = 0;		// id of the most recent request
		int auto_calib_active_ = 0;		// id of the request still waiting for the agent's answer, 0 if none
		json auto_calib_last_ = nullptr; // summary of the last finished one (shown by `ips.py calibrate auto` and /status)

		// metrics shown on the status page
		int64_t started_us_ = steady_us();
		std::deque<double> hub_ms_, e2e_ms_, track_ms_; // recent timings (hub work, capture->action, Pi tracking)
		std::deque<int64_t> frame_times_;				// arrival times, to compute frames per second
		std::map<int, uint64_t> last_seq_;				// last sequence number per camera (to spot drops)
		std::map<int, uint64_t> frames_by_cam_;
		uint64_t dropped_ = 0, bad_ = 0, actions_ = 0;
		std::map<std::string, uint64_t> gesture_counts_;
		std::deque<json> last_gestures_;
		uint64_t motion_frames_ = 0;                                  // hands messages that carried Johnny's motion data
		std::map<std::string, uint64_t> compare_hub_, compare_edge_;  // what each engine detected (excluding cursor moves)
		uint64_t jpeg_frames_ = 0;
		// camera view: newest preview per camera (replaced, never stored on disk) and whether the panel is shown
		struct LivePreview
		{
			std::shared_ptr<const std::string> jpeg;
			int64_t t_us = 0;
		};
		std::map<int, LivePreview> previews_;
		uint64_t preview_frames_ = 0;
		bool camera_view_ = false;
	};

} // namespace ips
