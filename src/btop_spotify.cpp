// SPDX-License-Identifier: Apache-2.0
//
// Spotify now playing box. Only displays the state file written by contrib/spotify/btop-spotify,
// all communication with Spotify happens in that helper.

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>

#include <fmt/format.h>
#include <unistd.h>

#include "btop_config.hpp"
#include "btop_draw.hpp"
#include "btop_shared.hpp"
#include "btop_theme.hpp"
#include "btop_tools.hpp"

namespace fs = std::filesystem;

namespace Spotify {
	string box;
	int x = 1, y = 1, width = 20;
	bool shown = false, redraw = true;

	namespace {
		//* The helper refreshes its state at least every 10 seconds while btop is running
		constexpr long long stale_ms = 30'000;

		using State = std::unordered_map<string, string>;

		//* Read the state file as the real user, in case btop is running with the SUID bit set
		State read_state() {
			State state;
			const char* home = std::getenv("HOME");
			if (home == nullptr) return state;

			const bool drop_priv = Global::real_uid != Global::set_uid;
			if (drop_priv and seteuid(Global::real_uid) != 0) return state;

			const fs::path path = fs::path(home) / ".cache/btop-spotify/state";
			std::error_code ec;
			if (fs::is_regular_file(path, ec)) {
				std::ifstream file(path);
				string line;
				for (int i = 0; i < 32 and std::getline(file, line); ++i) {
					const auto split = line.find('=');
					if (split == string::npos) continue;
					string value = line.substr(split + 1);
					std::erase_if(value, [](const unsigned char c) { return c < 0x20 or c == 0x7F; });
					state[line.substr(0, split)] = value;
				}
			}

			//? Failing here only means that privileged information is missing from other boxes
			if (drop_priv and seteuid(Global::set_uid) != 0) return state;
			return state;
		}

		string text(const State& state, const string& key) {
			const auto it = state.find(key);
			return it == state.end() ? "" : it->second;
		}

		long long number(const State& state, const string& key) {
			const string value = text(state, key);
			long long result = 0;
			std::from_chars(value.data(), value.data() + value.size(), result);
			return result;
		}

		//* Terminal columns used by a character
		int columns(const uint32_t c) {
			return (c >= 0x1100 and c <= 0x115F) or (c >= 0x2E80 and c <= 0xA4CF) or (c >= 0xAC00 and c <= 0xD7A3)
				or (c >= 0xF900 and c <= 0xFAFF) or (c >= 0xFE30 and c <= 0xFE6F) or (c >= 0xFF00 and c <= 0xFF60)
				or (c >= 0xFFE0 and c <= 0xFFE6) or (c >= 0x1F300 and c <= 0x1FAFF) or (c >= 0x20000 and c <= 0x3FFFD)
				? 2 : 1;
		}

		//* Cut <str> to fit in <space> columns and subtract the columns used from <space>
		string fit(const string& str, int& space) {
			size_t pos = 0;
			while (pos < str.size()) {
				const auto lead = static_cast<unsigned char>(str[pos]);
				const size_t len = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
				if (pos + len > str.size()) break;
				uint32_t c = len == 1 ? lead : lead & (0xFF >> (len + 1));
				for (size_t i = 1; i < len; ++i)
					c = (c << 6) | (static_cast<unsigned char>(str[pos + i]) & 0x3F);
				if (columns(c) > space) break;
				space -= columns(c);
				pos += len;
			}
			return str.substr(0, pos);
		}

		string format_time(const long long ms) {
			const long long s = ms / 1000;
			return s >= 3600
				? fmt::format("{}:{:02}:{:02}", s / 3600, s / 60 % 60, s % 60)
				: fmt::format("{}:{:02}", s / 60, s % 60);
		}
	}

	string draw(bool force_redraw) {
		if (Runner::stopping) return "";
		if (force_redraw) redraw = true;

		static Draw::Meter meter;
		static int meter_width = -1;

		string out;
		if (redraw) {
			//? The other boxes normally cover the rest of the screen
			if (Config::current_boxes.size() == 1) out += Term::clear;
			out += box;
			meter_width = -1;
			redraw = false;
		}

		const int inner = width - 4;
		const string blank(std::max(0, inner), ' ');
		const string line1 = Mv::to(y + 1, x + 2), line2 = Mv::to(y + 2, x + 2);
		out += Fx::ub + Theme::c("main_fg") + line1 + blank + line2 + blank + line1;

		const auto state = read_state();
		const auto now = static_cast<long long>(Tools::time_ms());
		const string status = text(state, "status");
		int space = inner;

		string notice;
		if (state.empty() or now - number(state, "heartbeat_ms") > stale_ms)
			notice = "Waiting for the btop-spotify helper...";
		else if (status == "login_needed")
			notice = "Not logged in, run: btop-spotify login";
		else if (status == "idle")
			notice = "Nothing playing";
		else if (status != "ok")
			notice = text(state, "message");

		if (not notice.empty())
			return out + Theme::c("inactive_fg") + fit(notice, space) + Fx::reset;

		const bool playing = number(state, "playing") != 0;
		const string icon = Config::getB("tty_mode") ? (playing ? "> " : "= ") : (playing ? "▶ " : "‖ ");
		space -= 2;
		out += Theme::c("hi_fg") + icon + Theme::c("title") + Fx::b + fit(text(state, "title"), space) + Fx::ub;
		const string artist = text(state, "artist"), album = text(state, "album");
		if (not artist.empty() and space >= 8) {
			space -= 3;
			out += Theme::c("main_fg") + " - " + fit(artist, space);
		}
		if (not album.empty() and space >= 8) {
			space -= 3;
			out += Theme::c("inactive_fg") + " - " + fit(album, space);
		}

		const long long duration = number(state, "duration_ms");
		if (duration > 0) {
			//? Advance the position between updates from the helper
			const long long elapsed = std::clamp(
				number(state, "progress_ms") + (playing ? now - number(state, "fetched_ms") : 0), 0LL, duration);
			const string left = format_time(elapsed), right = format_time(duration);
			const int new_width = inner - static_cast<int>(left.size() + right.size()) - 2;
			if (new_width != meter_width) {
				meter_width = new_width;
				meter = Draw::Meter{meter_width, "free"};
			}
			out += line2 + Theme::c("main_fg") + left + ' ' + meter(static_cast<int>(elapsed * 100 / duration))
				+ Theme::c("main_fg") + ' ' + Mv::to(y + 2, x + 2 + inner - static_cast<int>(right.size())) + right;
		}

		return out + Fx::reset;
	}
}
