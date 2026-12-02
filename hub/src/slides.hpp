// slides.hpp
// ---------------------------------------------------------------------------
// WHAT THIS FILE DECLARES
//   Help for the Slides app (ui/apps/slides.html), which shows a presentation inside the kiosk browser:
//     - slides_link(): turn a pasted link (Google Slides, PowerPoint for the web / OneDrive / SharePoint, a .pptx or
//       .pdf on the web, a PDF in data/decks, or a pasted <iframe> embed code) into the address that can be shown
//       inside our page's frame. Pure text work, no network.
//     - frame_refusal(): do a page's response headers forbid showing it in a frame (X-Frame-Options / CSP
//       frame-ancestors)? The browser gives a page no reliable way to find that out, so the hub checks for it.
//     - slides_resolve(): slides_link() plus, optionally, a header-only request that follows redirects (resolving
//       short links like 1drv.ms) and reports whether the deck will display. Network access goes through a
//       replaceable fetcher so the tests need no network.
// ---------------------------------------------------------------------------
#pragma once
#include <functional>
#include <map>
#include <string>

#include "common.hpp"

namespace ips
{

	// What a pasted link turned into.
	struct SlidesLink
	{
		bool ok = false;  // something worth trying to show
		std::string kind; // google_slides, google_slides_published, google_drive_file, onedrive, onedrive_embed, sharepoint,
						  // office_viewer, office_file, pdf, local_pdf, short_link, web, invalid
		std::string url;  // what to load in the frame
		std::string note; // advice for the person presenting (may be empty)
	};

	SlidesLink slides_link(const std::string &input);

	// One HTTP request WITHOUT following redirects: fills the status and the response headers (names lower-case,
	// repeated headers joined with ", "). Returns false with `error` set when the server cannot be reached.
	using HeaderFetcher = std::function<bool(const std::string &url, int &status,
											 std::map<std::string, std::string> &headers, std::string &error)>;
	HeaderFetcher https_header_fetcher(); // the real one (http and https, 6 s timeout, certificates verified)

	// Why these response headers stop the page from being shown inside our display page ("" = they allow it).
	std::string frame_refusal(const std::map<std::string, std::string> &headers);

	// The Slides app's "what should I show for this link?" question. With a fetcher, the deck address is also requested
	// (headers only, following up to 6 redirects) and "check" tells whether it will display:
	//   {"ok":true,"kind":"google_slides","url":"https://...","note":"...",
	//    "check":{"done":true,"frameable":false,"reason":"...","status":200,"final_url":"https://..."}}
	// Without a fetcher "check" is {"done":false}.
	json slides_resolve(const std::string &input, const HeaderFetcher *fetch);

} // namespace ips
