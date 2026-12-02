// camview.cpp
// ---------------------------------------------------------------------------
// WHAT THIS FILE DOES
//   Geometry for the camera view panel (see camview.hpp). Areas and edge fractions are measured by sampling:
//   a screen point counts as "seen" when the camera point that maps onto it lies inside the camera image. That
//   stays correct for any perspective (no polygon clipping, no special cases when the camera's horizon is near).
// ---------------------------------------------------------------------------
#include "camview.hpp"

#include <cmath>
#include <cstdio>
#include <string>

namespace ips
{

	bool invert_homography(const Homography &hm, Homography &out)
	{
		const auto &a = hm.h;
		// Adjugate (transposed cofactors) divided by the determinant.
		std::array<double, 9> c{
			a[4] * a[8] - a[5] * a[7], a[2] * a[7] - a[1] * a[8], a[1] * a[5] - a[2] * a[4],
			a[5] * a[6] - a[3] * a[8], a[0] * a[8] - a[2] * a[6], a[2] * a[3] - a[0] * a[5],
			a[3] * a[7] - a[4] * a[6], a[1] * a[6] - a[0] * a[7], a[0] * a[4] - a[1] * a[3]};
		double det = a[0] * c[0] + a[1] * c[3] + a[2] * c[6];
		if (!std::isfinite(det) || std::fabs(det) < 1e-12)
			return false;
		// A homography is only defined up to scale: normalize so the last entry is 1 (or just by det if it is ~0).
		double s = std::fabs(c[8]) > 1e-12 ? c[8] : det;
		for (int i = 0; i < 9; ++i)
			out.h[i] = c[i] / s;
		return true;
	}

	namespace
	{
		// Where screen point s (fractions) comes from in the camera image; false when it maps to infinity.
		bool to_cam(const Homography &inv, Vec2 s, Vec2 &c)
		{
			const auto &h = inv.h;
			double w = h[6] * s.x + h[7] * s.y + h[8];
			if (std::fabs(w) < 1e-12)
				return false;
			c = {(h[0] * s.x + h[1] * s.y + h[2]) / w, (h[3] * s.x + h[4] * s.y + h[5]) / w};
			return std::isfinite(c.x) && std::isfinite(c.y);
		}
		bool seen(const Homography &inv, Vec2 s)
		{
			Vec2 c;
			return to_cam(inv, s, c) && c.x >= 0 && c.x <= 1 && c.y >= 0 && c.y <= 1;
		}
		// Fraction of an axis-aligned screen box [x0,x1]x[y0,y1] that is seen (n x n sample grid).
		double box_seen(const Homography &inv, double x0, double y0, double x1, double y1, int n)
		{
			int k = 0;
			for (int j = 0; j < n; ++j)
				for (int i = 0; i < n; ++i)
					k += seen(inv, {x0 + (x1 - x0) * (i + 0.5) / n, y0 + (y1 - y0) * (j + 0.5) / n});
			return double(k) / (n * n);
		}
	} // namespace

	ViewCoverage view_coverage(const Homography &cam_to_screen, double bw, double bh)
	{
		ViewCoverage v;
		Homography inv;
		if (!invert_homography(cam_to_screen, inv))
			return v; // a broken calibration sees nothing
		v.screen_seen = box_seen(inv, 0, 0, 1, 1, 100);
		// Edges: top (y=0), right (x=1), bottom (y=1), left (x=0).
		const int n = 200;
		for (int e = 0; e < 4; ++e)
		{
			int k = 0;
			for (int i = 0; i < n; ++i)
			{
				double t = (i + 0.5) / n;
				Vec2 s = e == 0 ? Vec2{t, 0} : e == 1 ? Vec2{1, t} : e == 2 ? Vec2{t, 1} : Vec2{0, t};
				k += seen(inv, s);
			}
			v.edges[e] = double(k) / n;
		}
		const Vec2 corners[4] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
		for (int i = 0; i < 4; ++i)
		{
			Vec2 c;
			if (to_cam(inv, corners[i], c) && std::fabs(c.x) < 1e6 && std::fabs(c.y) < 1e6)
				v.corners[i] = c;
		}
		v.corner_seen = {box_seen(inv, 0, 0, bw, bh, 20), box_seen(inv, 1 - bw, 0, 1, bh, 20),
						 box_seen(inv, 1 - bw, 1 - bh, 1, 1, 20), box_seen(inv, 0, 1 - bh, bw, 1, 20)};
		return v;
	}

	std::string coverage_summary(const ViewCoverage &c)
	{
		char buf[64];
		std::snprintf(buf, sizeof buf, "camera sees %d%% of the screen", int(std::lround(c.screen_seen * 100)));
		std::string s = buf, none, part;
		const char *names[4] = {"top", "right", "bottom", "left"};
		for (int e = 0; e < 4; ++e)
		{
			if (c.edges[e] >= 0.98)
				continue; // fully visible: not listed
			std::string &list = c.edges[e] < 0.02 ? none : part;
			list += (list.empty() ? "" : ", ") + std::string(names[e]);
		}
		if (!none.empty())
			s += "; not visible: " + none + " edge" + (none.find(',') != std::string::npos ? "s" : "");
		if (!part.empty())
			s += "; partly visible: " + part + " edge" + (part.find(',') != std::string::npos ? "s" : "");
		if (none.empty() && part.empty())
			s += "; all edges visible";
		return s;
	}

} // namespace ips
