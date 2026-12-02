// ai.hpp: ai_ask(), used by the AI-chat app (POST /api/ai). The API key is read from the hub's
// environment (.env), so it never reaches the Pi or the browser.
#pragma once
#include <string>

#include "common.hpp"

namespace ips
{

	// Returns {"ok":true,"text":...} or {"ok":false,"error":...}. `status` receives the HTTP status
	// the hub should answer with (200 ok, 503 not configured, 502 provider unreachable, or the provider's).
	json ai_ask(const std::string &prompt, int &status);

} // namespace ips
