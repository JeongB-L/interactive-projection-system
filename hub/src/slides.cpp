// slides.cpp
// ---------------------------------------------------------------------------
// WHAT THIS FILE DOES
//   Implements slides.hpp: converting pasted presentation links into addresses that work inside a frame, and
//   checking (over the network, headers only) whether a site allows being framed at all.
//   Why the forms below (researched, Dec 2026):
//     Google Slides  /d/<id>/edit, /view, /present, /preview  ->  /d/<id>/embed?...   (the "Publish to web" embed
//                    player; works for decks shared "Anyone with the link"; arrow keys change slides when it has focus)
//                    published /d/e/<id>/pub  ->  /d/e/<id>/embed
//     Google Drive   /file/d/<id>/view  ->  /file/d/<id>/preview   (Drive's own viewer allows framing)
//     OneDrive       view.aspx / edit.aspx / redir?resid=..&authkey=..  ->  onedrive.live.com/embed?resid=..&authkey=..&em=2
//     SharePoint     .../_layouts/15/Doc.aspx?sourcedoc=..&action=edit|view  ->  action=embedview
//     Office viewer  view.officeapps.live.com/op/view.aspx  ->  /op/embed.aspx;  any public .pptx/.ppt/.odp file URL
//                    ->  view.officeapps.live.com/op/embed.aspx?src=<url>
//     PDF            shown by Firefox's built-in viewer (#zoom=page-fit: one page per screen, arrows turn pages)
//   Short links (1drv.ms, SharePoint /:p:/ share links) can only be converted after following their redirects.
// ---------------------------------------------------------------------------
#include "slides.hpp"

#include <algorithm>
#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast.hpp>
#include <boost/beast/ssl.hpp>
#include <regex>
#include <sstream>

namespace ips
{

	namespace
	{
		std::string lower(std::string s)
		{
			std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c)
						   { return char(std::tolower(c)); });
			return s;
		}

		std::string trim(const std::string &s)
		{
			size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
			return a == std::string::npos ? "" : s.substr(a, b - a + 1);
		}

		bool ends_with(const std::string &s, const std::string &tail)
		{
			return s.size() >= tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0;
		}

		// A URL split into its parts (only what the conversions need).
		struct Url
		{
			std::string scheme, host, path, query, fragment; // host lower-case (may include :port); path starts with '/'
		};

		bool split_url(const std::string &s, Url &u)
		{
			auto se = s.find("://");
			if (se == std::string::npos)
				return false;
			u.scheme = lower(s.substr(0, se));
			std::string rest = s.substr(se + 3);
			auto hash = rest.find('#');
			if (hash != std::string::npos)
			{
				u.fragment = rest.substr(hash + 1);
				rest.erase(hash);
			}
			auto q = rest.find('?');
			if (q != std::string::npos)
			{
				u.query = rest.substr(q + 1);
				rest.erase(q);
			}
			auto slash = rest.find('/');
			u.host = lower(rest.substr(0, slash));
			u.path = slash == std::string::npos ? "/" : rest.substr(slash);
			auto at = u.host.rfind('@'); // drop any user:password@ part
			if (at != std::string::npos)
				u.host.erase(0, at + 1);
			return !u.host.empty();
		}

		std::string host_only(const std::string &host) { return host.substr(0, host.find(':')); }

		// The value of one query parameter ("" when missing); not decoded (we only pass it on).
		std::string param(const std::string &query, const std::string &name)
		{
			size_t pos = 0;
			while (pos <= query.size())
			{
				size_t amp = query.find('&', pos);
				std::string part = query.substr(pos, amp == std::string::npos ? std::string::npos : amp - pos);
				auto eq = part.find('=');
				if (lower(part.substr(0, eq)) == lower(name))
					return eq == std::string::npos ? "" : part.substr(eq + 1);
				if (amp == std::string::npos)
					break;
				pos = amp + 1;
			}
			return "";
		}

		// The query with parameter `name` set to `value` (replacing it, or appending it).
		std::string set_param(const std::string &query, const std::string &name, const std::string &value)
		{
			std::string out;
			bool done = false;
			size_t pos = 0;
			while (pos < query.size())
			{
				size_t amp = query.find('&', pos);
				std::string part = query.substr(pos, amp == std::string::npos ? std::string::npos : amp - pos);
				if (lower(part.substr(0, part.find('='))) == lower(name))
				{
					if (done)
						part.clear();
					else
						part = name + "=" + value;
					done = true;
				}
				if (!part.empty())
					out += (out.empty() ? "" : "&") + part;
				if (amp == std::string::npos)
					break;
				pos = amp + 1;
			}
			if (!done)
				out += (out.empty() ? "" : "&") + name + "=" + value;
			return out;
		}

		std::string percent_encode(const std::string &s)
		{
			static const char *hex = "0123456789ABCDEF";
			std::string out;
			for (unsigned char c : s)
				if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
					out += char(c);
				else
				{
					out += '%';
					out += hex[c >> 4];
					out += hex[c & 15];
				}
			return out;
		}

		// The src="..." of a pasted <iframe ...> embed code (HTML entities &amp; undone), or "" if there is none.
		std::string iframe_src(const std::string &html)
		{
			static const std::regex re(R"re(<iframe[^>]*\ssrc\s*=\s*["']([^"']+)["'])re", std::regex::icase);
			std::smatch m;
			if (!std::regex_search(html, m, re))
				return "";
			std::string s = m[1];
			for (size_t p; (p = s.find("&amp;")) != std::string::npos;)
				s.replace(p, 5, "&");
			return s;
		}

		const char *kSharedNote = "If it does not show, the deck is probably not public: share it as 'Anyone with the link can view', "
								  "or use File > Share > Publish to web and paste that link.";
		const char *kOfficeNote = "If it does not show, open the deck in PowerPoint for the web, choose File > Share > Embed, "
								  "and paste the embed code here.";
	} // namespace

	SlidesLink slides_link(const std::string &input)
	{
		SlidesLink r;
		std::string s = trim(input);
		if (s.find("<iframe") != std::string::npos || s.find("<IFRAME") != std::string::npos)
		{
			s = iframe_src(s);
			if (s.empty())
				return {false, "invalid", "", "That embed code has no src=\"...\" address."};
		}
		if (s.empty())
			return {false, "invalid", "", "Paste a link to a presentation first."};
		// A PDF copied into data/decks (served by the hub at /decks/...).
		if (s.rfind("/decks/", 0) == 0)
			return {true, "local_pdf", s + (s.find('#') == std::string::npos ? "#zoom=page-fit&pagemode=none" : ""), ""};
		// A link typed without "https://".
		if (s.find("://") == std::string::npos)
		{
			std::string head = lower(s.substr(0, s.find('/')));
			if (head.find('.') == std::string::npos || head.find(' ') != std::string::npos)
				return {false, "invalid", "", "That does not look like a web address."};
			s = "https://" + s;
		}
		Url u;
		if (!split_url(s, u) || (u.scheme != "http" && u.scheme != "https"))
			return {false, "invalid", "", "Only web links (https://...) can be shown."};
		for (char c : s)
			if (static_cast<unsigned char>(c) < 32 || c == ' ' || c == '"' || c == '<' || c == '>')
				return {false, "invalid", "", "That address contains spaces or other characters a link cannot have."};
		std::string host = host_only(u.host), lpath = lower(u.path);
		r.ok = true;

		// Google Slides (also /a/<domain>/ and /u/<n>/ variants, and published /d/e/<id>/ decks).
		static const std::regex g_slides(R"(^/(?:a/[^/]+/)?presentation/(?:u/\d+/)?d/(e/)?([A-Za-z0-9_-]{10,})(?:/.*)?$)");
		std::smatch m;
		if (host == "docs.google.com" && std::regex_match(u.path, m, g_slides))
		{
			bool published = m[1].matched;
			std::string slide = param(u.fragment, "slide"); // "#slide=id.p5" keeps the slide you were on
			r.kind = published ? "google_slides_published" : "google_slides";
			r.url = "https://docs.google.com/presentation/d/" + std::string(published ? "e/" : "") + m[2].str() +
					"/embed?start=false&loop=false&delayms=60000" + (slide.empty() ? "" : "&slide=" + slide);
			r.note = published ? "" : kSharedNote;
			return r;
		}
		// A file in Google Drive (e.g. an uploaded .pptx or .pdf): Drive's preview page can be framed.
		static const std::regex g_drive(R"(^/file/(?:u/\d+/)?d/([A-Za-z0-9_-]{10,})(?:/.*)?$)");
		if (host == "drive.google.com" && (std::regex_match(u.path, m, g_drive) || (u.path == "/open" && !param(u.query, "id").empty())))
		{
			std::string id = m.size() > 1 && m[1].matched ? m[1].str() : param(u.query, "id");
			r.kind = "google_drive_file";
			r.url = "https://drive.google.com/file/d/" + id + "/preview";
			r.note = "Shown with Google Drive's viewer, where arrow keys may scroll instead of turning pages. Opening it in "
					 "Google Slides (File > Open with) and pasting that link works better.";
			return r;
		}
		// OneDrive (personal): view / edit / redir links carry resid (+ authkey for shared files).
		if (host == "onedrive.live.com")
		{
			if (lpath.rfind("/embed", 0) == 0)
			{
				r.kind = "onedrive_embed";
				r.url = s;
				return r;
			}
			std::string resid = param(u.query, "resid");
			if (!resid.empty())
			{
				std::string q = "resid=" + resid;
				if (!param(u.query, "authkey").empty())
					q += "&authkey=" + param(u.query, "authkey");
				r.kind = "onedrive";
				r.url = "https://onedrive.live.com/embed?" + q + "&em=2";
				r.note = kOfficeNote;
				return r;
			}
			r.kind = "web";
			r.url = s;
			r.note = std::string("This OneDrive link has no file id in it. ") + kOfficeNote;
			return r;
		}
		// Short links: where they lead is only known after following their redirects (slides_resolve does).
		if (host == "1drv.ms" || (ends_with(host, ".sharepoint.com") && std::regex_search(u.path, std::regex(R"(^/:[a-z]:/)"))))
		{
			r.kind = "short_link";
			r.url = s;
			r.note = kOfficeNote;
			return r;
		}
		// SharePoint / OneDrive for work: the document page has an embed mode.
		if (ends_with(host, ".sharepoint.com") && lpath.find("/_layouts/15/doc.aspx") != std::string::npos)
		{
			r.kind = "sharepoint";
			r.url = u.scheme + "://" + u.host + u.path + "?" + set_param(u.query, "action", "embedview");
			r.note = "Work / school files usually show only to signed-in people in your organization. " + std::string(kOfficeNote);
			return r;
		}
		if (ends_with(host, ".sharepoint.com") && lpath.find("/_layouts/15/embed.aspx") != std::string::npos)
		{
			r.kind = "sharepoint";
			r.url = s;
			return r;
		}
		// Microsoft's Office viewer for public files.
		if (host == "view.officeapps.live.com")
		{
			r.kind = "office_viewer";
			r.url = "https://view.officeapps.live.com/op/embed.aspx" + (u.query.empty() ? "" : "?" + u.query);
			return r;
		}
		// A PowerPoint / OpenDocument file somewhere on the web: Microsoft's viewer can show it if it is public.
		for (const char *ext : {".pptx", ".ppt", ".ppsx", ".pps", ".odp"})
			if (ends_with(lpath, ext))
			{
				r.kind = "office_file";
				r.url = "https://view.officeapps.live.com/op/embed.aspx?src=" + percent_encode(s.substr(0, s.find('#')));
				r.note = "Shown with Microsoft's online viewer, which needs the file to be downloadable by anyone.";
				return r;
			}
		// A PDF: Firefox's built-in viewer, one page per screen.
		if (ends_with(lpath, ".pdf"))
		{
			r.kind = "pdf";
			r.url = s.substr(0, s.find('#')) + "#zoom=page-fit&pagemode=none";
			return r;
		}
		r.kind = "web";
		r.url = s;
		r.note = "Not a link the Slides app recognizes; it is shown as an ordinary web page. Arrow keys still go to it.";
		return r;
	}

	std::string frame_refusal(const std::map<std::string, std::string> &headers)
	{
		// Modern browsers obey CSP frame-ancestors and then ignore X-Frame-Options.
		auto csp = headers.find("content-security-policy");
		if (csp != headers.end())
		{
			bool seen = false, refused = false;
			// Several policies (comma-separated) are all enforced; each has ';'-separated directives.
			std::string all = lower(csp->second);
			size_t pos = 0;
			while (pos <= all.size())
			{
				size_t comma = all.find(',', pos);
				std::string policy = all.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
				size_t dpos = 0;
				while (dpos <= policy.size())
				{
					size_t semi = policy.find(';', dpos);
					std::string d = trim(policy.substr(dpos, semi == std::string::npos ? std::string::npos : semi - dpos));
					if (d.rfind("frame-ancestors", 0) == 0)
					{
						seen = true;
						bool allowed = false;
						std::istringstream words(d.substr(15));
						for (std::string w; words >> w;)
							if (w == "*" || w == "http:" || w.find("127.0.0.1") != std::string::npos || w.find("localhost") != std::string::npos)
								allowed = true;
						refused = refused || !allowed;
					}
					if (semi == std::string::npos)
						break;
					dpos = semi + 1;
				}
				if (comma == std::string::npos)
					break;
				pos = comma + 1;
			}
			if (seen)
				return refused ? "the site only allows itself to be shown inside its own pages (Content-Security-Policy frame-ancestors)" : "";
		}
		auto xfo = headers.find("x-frame-options");
		if (xfo != headers.end())
		{
			std::string v = lower(xfo->second);
			if (v.find("deny") != std::string::npos || v.find("sameorigin") != std::string::npos)
				return "the site refuses to be shown inside another page (X-Frame-Options: " + trim(xfo->second) + ")";
		}
		auto cd = headers.find("content-disposition");
		if (cd != headers.end() && lower(cd->second).find("attachment") != std::string::npos)
			return "the address downloads a file instead of showing it";
		return "";
	}

	namespace
	{
		// Resolve a Location header against the URL it came from.
		std::string absolute_location(const std::string &base, const std::string &loc)
		{
			if (loc.find("://") != std::string::npos)
				return loc;
			Url b;
			split_url(base, b);
			if (loc.rfind("//", 0) == 0)
				return b.scheme + ":" + loc;
			if (!loc.empty() && loc[0] == '/')
				return b.scheme + "://" + b.host + loc;
			std::string dir = b.path.substr(0, b.path.rfind('/') + 1);
			return b.scheme + "://" + b.host + dir + loc;
		}

		bool is_login_host(const std::string &host)
		{
			for (const char *h : {"accounts.google.com", "login.microsoftonline.com", "login.live.com", "login.microsoft.com"})
				if (host == h)
					return true;
			return false;
		}

		struct Probe
		{
			bool reached = false;
			int status = 0;
			std::string final_url, reason, error;
			std::vector<std::string> hops; // every address visited, first to last
		};

		Probe probe(const std::string &start, const HeaderFetcher &fetch)
		{
			Probe p;
			std::string url = start.substr(0, start.find('#'));
			for (int hop = 0; hop < 7; ++hop)
			{
				p.hops.push_back(url);
				p.final_url = url;
				Url u;
				split_url(url, u);
				if (is_login_host(host_only(u.host)))
				{
					p.reached = true;
					p.reason = "the deck asks for a sign-in, so it is not public. Share it as 'Anyone with the link can view', "
							   "or use Publish to web / Embed and paste that link";
					return p;
				}
				std::map<std::string, std::string> h;
				if (!fetch(url, p.status, h, p.error))
					return p;
				p.reached = true;
				if (p.status >= 300 && p.status < 400 && h.count("location"))
				{
					url = absolute_location(url, trim(h["location"]));
					continue;
				}
				if (p.status == 401 || p.status == 403)
					p.reason = "the server says this deck is private (HTTP " + std::to_string(p.status) + "). Share it publicly or publish it";
				else if (p.status == 404)
					p.reason = "nothing was found at that address (HTTP 404). Check the link";
				else if (p.status >= 400)
					p.reason = "the server answered with an error (HTTP " + std::to_string(p.status) + ")";
				else
					p.reason = frame_refusal(h);
				return p;
			}
			p.reason = "the address redirects too many times";
			return p;
		}
	} // namespace

	json slides_resolve(const std::string &input, const HeaderFetcher *fetch)
	{
		SlidesLink l = slides_link(input);
		json out = {{"ok", l.ok}, {"kind", l.kind}, {"url", l.url}, {"note", l.note}, {"check", {{"done", false}}}};
		if (!l.ok || !fetch || l.kind == "local_pdf")
			return out;
		Probe p = probe(l.url, *fetch);
		// A short link (or any redirect) may lead to an address we know how to convert: use that instead.
		if (l.kind == "short_link" || l.kind == "web")
			for (size_t i = 1; i < p.hops.size(); ++i)
			{
				SlidesLink better = slides_link(p.hops[i]);
				if (better.ok && better.kind != "web" && better.kind != "short_link")
				{
					l = better;
					out["kind"] = l.kind;
					out["url"] = l.url;
					out["note"] = l.note;
					out["resolved_from"] = input.substr(0, 500);
					p = probe(l.url, *fetch);
					break;
				}
			}
		json check = {{"done", p.reached}, {"status", p.status}, {"final_url", p.final_url.substr(0, 500)}};
		if (!p.reached)
			check["error"] = "could not check the link (offline?): " + p.error;
		else
		{
			check["frameable"] = p.reason.empty();
			if (!p.reason.empty())
				check["reason"] = p.reason;
		}
		out["check"] = check;
		return out;
	}

	// ---- the real fetcher ------------------------------------------------------------------

	HeaderFetcher https_header_fetcher()
	{
		return [](const std::string &url, int &status, std::map<std::string, std::string> &headers, std::string &error) -> bool
		{
			namespace beast = boost::beast;
			namespace http = beast::http;
			namespace net = boost::asio;
			namespace ssl = net::ssl;
			using tcp = net::ip::tcp;
			Url u;
			if (!split_url(url, u) || (u.scheme != "https" && u.scheme != "http"))
			{
				error = "unsupported address";
				return false;
			}
			std::string host = host_only(u.host);
			std::string port = u.host.find(':') != std::string::npos ? u.host.substr(u.host.find(':') + 1) : (u.scheme == "https" ? "443" : "80");
			std::string target = u.path + (u.query.empty() ? "" : "?" + u.query);
			try
			{
				net::io_context ioc;
				tcp::resolver resolver(ioc);
				http::request<http::empty_body> req{http::verb::get, target, 11};
				req.set(http::field::host, host);
				// A browser-like identity: some sites send different headers to unknown clients.
				req.set(http::field::user_agent, "Mozilla/5.0 (X11; Linux aarch64; rv:128.0) Gecko/20100101 Firefox/128.0");
				req.set(http::field::accept, "text/html,application/xhtml+xml,*/*;q=0.8");
				beast::flat_buffer buf;
				http::response_parser<http::empty_body> parser;
				parser.skip(true); // headers only: the body is never read
				auto collect = [&](const auto &res)
				{
					status = int(res.result_int());
					for (const auto &f : res)
					{
						std::string k = lower(std::string(f.name_string())), v(f.value());
						headers[k] = headers.count(k) ? headers[k] + ", " + v : v;
					}
				};
				if (u.scheme == "https")
				{
					ssl::context ctx(ssl::context::tls_client);
					ctx.set_default_verify_paths();
					std::string ca = env_or("SSL_CERT_FILE");
					if (!ca.empty())
						ctx.load_verify_file(ca);
					ctx.set_verify_mode(ssl::verify_peer);
					beast::ssl_stream<beast::tcp_stream> stream(ioc, ctx);
					if (!SSL_set_tlsext_host_name(stream.native_handle(), host.c_str()))
						throw std::runtime_error("SNI failed");
					stream.set_verify_callback(ssl::host_name_verification(host));
					beast::get_lowest_layer(stream).expires_after(std::chrono::seconds(6));
					beast::get_lowest_layer(stream).connect(resolver.resolve(host, port));
					stream.handshake(ssl::stream_base::client);
					http::write(stream, req);
					http::read_header(stream, buf, parser);
					collect(parser.get());
				}
				else
				{
					beast::tcp_stream stream(ioc);
					stream.expires_after(std::chrono::seconds(6));
					stream.connect(resolver.resolve(host, port));
					http::write(stream, req);
					http::read_header(stream, buf, parser);
					collect(parser.get());
				}
				return true;
			}
			catch (const std::exception &e)
			{
				error = e.what();
				return false;
			}
		};
	}

} // namespace ips
