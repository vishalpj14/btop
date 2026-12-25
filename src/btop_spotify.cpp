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
#include <utility>
#include <vector>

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
	int x = 1, y = 1, width = 20, height = min_height;
	bool shown = false, redraw = true;

	namespace {
		//* The helper refreshes its state at least every 10 seconds while btop is running
		constexpr long long stale_ms = 30'000;

		struct State {
			std::unordered_map<string, string> values;
			vector<std::pair<long long, string>> lyrics; // start in milliseconds and text
		};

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
				for (int i = 0; i < 2000 and std::getline(file, line); ++i) {
					const auto split = line.find('=');
					if (split == string::npos) continue;
					string value = line.substr(split + 1);
					std::erase_if(value, [](const unsigned char c) { return c < 0x20 or c == 0x7F; });
					const string key = line.substr(0, split);
					if (key == "line") {
						long long start = 0;
						std::from_chars(value.data(), value.data() + value.size(), start);
						const auto space = value.find(' ');
						state.lyrics.emplace_back(start, space == string::npos ? "" : value.substr(space + 1));
					}
					else state.values[key] = value;
				}
			}

			//? Failing here only means that privileged information is missing from other boxes
			if (drop_priv and seteuid(Global::set_uid) != 0) return state;
			return state;
		}

		string text(const State& state, const string& key) {
			const auto it = state.values.find(key);
			return it == state.values.end() ? "" : it->second;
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

		//* Split <str> at spaces into rows of at most <row_width> columns
		vector<string> wrap(const string& str, const int row_width) {
			vector<string> rows;
			string row;
			int space = row_width;
			for (string word : Tools::ssplit(str)) {
				int left = space - (row.empty() ? 0 : 1);
				if (left > 0 and fit(word, left) == word) {
					row += (row.empty() ? "" : " ") + word;
					space = left;
					continue;
				}
				if (not row.empty()) rows.push_back(row);
				//? Break words that are longer than a whole row
				while (true) {
					space = row_width;
					row = fit(word, space);
					if (row.empty() or row.size() == word.size()) break;
					rows.push_back(row);
					word.erase(0, row.size());
				}
			}
			if (not row.empty()) rows.push_back(row);
			return rows;
		}

		string format_time(const long long ms) {
			const long long s = ms / 1000;
			return s >= 3600
				? fmt::format("{}:{:02}:{:02}", s / 3600, s / 60 % 60, s % 60)
				: fmt::format("{}:{:02}", s / 60, s % 60);
		}

		struct Color {
			int r = 0, g = 0, b = 0;
			bool valid = false;
		};

		//* Convert "#rrggbb"
		Color color(const string& hex) {
			int value = 0;
			if (hex.size() != 7 or hex[0] != '#') return {};
			const char* end = hex.data() + hex.size();
			const auto result = std::from_chars(hex.data() + 1, end, value, 16);
			if (result.ec != std::errc{} or result.ptr != end) return {};
			return {(value >> 16) & 0xFF, (value >> 8) & 0xFF, value & 0xFF, true};
		}

		string escape(const Color& c) {
			return Theme::dec_to_color(c.r, c.g, c.b, Config::getB("lowcolor"), "fg");
		}

		//* Progress bar fading from <from> to <to>
		string progress_bar(const int bar_width, const int percent, const Color& from, const Color& to) {
			string out;
			const int filled = bar_width * percent / 100;
			for (int i = 0; i < filled; ++i) {
				const auto mix = [&](const int a, const int b) { return a + (b - a) * i / bar_width; };
				out += escape({mix(from.r, to.r), mix(from.g, to.g), mix(from.b, to.b), true}) + "■";
			}
			out += Theme::c("meter_bg");
			for (int i = filled; i < bar_width; ++i) out += "■";
			return out;
		}
	}

	string draw(bool force_redraw) {
		if (Runner::stopping) return "";
		if (force_redraw) redraw = true;

		static Draw::Meter meter;
		static int meter_width = -1;
		static string old_accent;

		const auto state = read_state();
		const auto now = static_cast<long long>(Tools::time_ms());
		const string status = text(state, "status");
		const bool tty_mode = Config::getB("tty_mode");

		string notice;
		if (state.values.empty() or now - number(state, "heartbeat_ms") > stale_ms)
			notice = "Waiting for the btop-spotify helper...";
		else if (status == "login_needed")
			notice = "Not logged in, run: btop-spotify login";
		else if (status == "idle")
			notice = "Nothing playing";
		else if (status != "ok")
			notice = text(state, "message");

		//? Colors of the album cover, the theme is used when there are none
		const string accent = (notice.empty() and not tty_mode) ? text(state, "accent") : "";
		const Color first = color(accent), second = color(text(state, "accent2"));
		const bool colored = first.valid and second.valid;
		const string line_color = colored ? escape(first) : Theme::c("cpu_box");
		const string hi_color = colored ? escape(first) : Theme::c("hi_fg");
		const string artist_color = colored ? escape(second) : Theme::c("main_fg");

		string out;
		if (redraw or accent != old_accent) {
			//? The other boxes normally cover the rest of the screen
			if (redraw and Config::current_boxes.size() == 1) out += Term::clear;
			box = Draw::createBox(x, y, width, height, line_color, true, hi_color + 'S' + Theme::c("title") + "potify");
			out += box;
			old_accent = accent;
			meter_width = -1;
			redraw = false;
		}

		const int inner = width - 4;
		const string blank(std::max(0, inner), ' ');
		out += Fx::ub + Theme::c("main_fg");
		for (int row = 1; row < height - 1; ++row) out += Mv::to(y + row, x + 2) + blank;

		//? With enough height the album gets its own line and lyrics are shown below, without lyrics the text is centered
		const bool tall = height >= 7;
		const bool lyrics = height >= 8 and notice.empty() and not state.lyrics.empty();
		const int top = y + 1 + (tall and not lyrics ? (height - 7) / 2 : 0);
		const int bar_y = top + (lyrics ? 3 : tall ? 4 : 2);
		out += Mv::to(top, x + 2);

		int space = inner;
		if (not notice.empty())
			return out + Theme::c("main_fg") + fit(notice, space) + Fx::reset;

		const bool playing = number(state, "playing") != 0;
		const string icon = tty_mode ? (playing ? "> " : "= ") : (playing ? "▶ " : "‖ ");
		space -= 2;
		out += hi_color + icon + Theme::c("title") + Fx::b + fit(text(state, "title"), space) + Fx::ub;

		space = inner;
		const string artist = text(state, "artist"), album = text(state, "album");
		out += Mv::to(top + 1, x + 2) + artist_color + fit(artist, space);
		if (tall) {
			space = inner;
			out += Mv::to(top + 2, x + 2) + Theme::c("main_fg") + fit(album, space);
		}
		else if (not album.empty() and space >= 8) {
			if (not artist.empty()) {
				space -= 3;
				out += Theme::c("main_fg") + " - ";
			}
			out += Theme::c("main_fg") + fit(album, space);
		}

		const long long duration = number(state, "duration_ms");
		long long elapsed = 0;
		if (duration > 0) {
			//? Advance the position between updates from the helper
			elapsed = std::clamp(
				number(state, "progress_ms") + (playing ? now - number(state, "fetched_ms") : 0), 0LL, duration);
			const string left = format_time(elapsed), right = format_time(duration);
			const int percent = static_cast<int>(elapsed * 100 / duration);
			const int new_width = inner - static_cast<int>(left.size() + right.size()) - 2;
			if (new_width != meter_width) {
				meter_width = new_width;
				meter = Draw::Meter{meter_width, "free"};
			}
			out += Mv::to(bar_y, x + 2) + Theme::c("main_fg") + left + ' '
				+ (colored ? progress_bar(meter_width, percent, first, second) : meter(percent))
				+ Theme::c("main_fg") + Mv::to(bar_y, x + 2 + inner - static_cast<int>(right.size())) + right;
		}

		if (lyrics) {
			//? The current line in color followed by the next ones, or only the next ones before the first line
			int row_y = bar_y + 2;
			const int end_y = y + height - 1;
			size_t next = 0;
			while (next < state.lyrics.size() and state.lyrics[next].first <= elapsed) ++next;
			for (size_t i = next > 0 ? next - 1 : 0; i < state.lyrics.size() and row_y < end_y; ++i) {
				const bool current = i + 1 == next;
				auto rows = wrap(state.lyrics[i].second, inner);
				if (rows.empty()) {
					if (not current) continue;
					rows.push_back(tty_mode ? "..." : "♪");
				}
				out += current ? hi_color + Fx::b : Fx::ub + Theme::c("main_fg");
				for (const auto& row : rows) {
					if (row_y >= end_y) break;
					out += Mv::to(row_y++, x + 2) + row;
				}
				out += Fx::ub;
			}
		}

		return out + Fx::reset;
	}
}
