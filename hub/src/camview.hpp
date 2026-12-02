// camview.hpp
// ---------------------------------------------------------------------------
// WHAT THIS FILE DECLARES
//   The geometry behind the "camera view" panel (pure math, no state): given one camera's calibration
//   (camera point -> fraction of the screen), work out what part of the projected screen the camera can see,
//   where the screen's outline lies in the camera image, and which screen corner is least visible to the camera
//   (the panel goes there, so the camera does not watch its own picture of a hand).
// ---------------------------------------------------------------------------
#pragma once
#include <array>
#include <optional>

#include "gesture.hpp"

namespace ips
{

	// The inverse of a homography (scaled so h[8] = 1 when possible). Returns false for a singular matrix.
	bool invert_homography(const Homography &h, Homography &out);

	// What one calibrated camera can see of the projected screen.
	struct ViewCoverage
	{
		double screen_seen = 0;			   // fraction (0..1) of the screen's area that lies inside the camera image
		std::array<double, 4> edges{};	   // fraction of each screen edge inside the camera image: top, right, bottom, left
		std::array<std::optional<Vec2>, 4> corners; // screen corners (TL, TR, BR, BL) in normalized camera coords
													 // (may be outside 0..1; empty when at infinity)
		std::array<double, 4> corner_seen{}; // fraction of a corner box (see `box`) visible: TL, TR, BR, BL
	};

	// `cam_to_screen` maps a normalized camera point (the hand landmarks' space) to a fraction of the screen.
	// `box_w`, `box_h`: size of the corner box (fractions of the screen) used for `corner_seen`.
	ViewCoverage view_coverage(const Homography &cam_to_screen, double box_w = 0.3, double box_h = 0.3);

	// A one-line description for people, e.g. "camera sees 55% of the screen; top edge not visible".
	std::string coverage_summary(const ViewCoverage &c);

} // namespace ips
