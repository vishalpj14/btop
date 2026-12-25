"""Tests btop-spotify against a fake Spotify. Run: python3 contrib/spotify/test_btop_spotify.py"""
import importlib.machinery
import importlib.util
import io
import json
import stat
import tempfile
import threading
import time
import unittest
import urllib.parse
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
from unittest import mock

path = str(Path(__file__).with_name("btop-spotify"))
loader = importlib.machinery.SourceFileLoader("btop_spotify", path)
mod = importlib.util.module_from_spec(importlib.util.spec_from_loader("btop_spotify", loader))
loader.exec_module(mod)

TRACK = {"is_playing": True, "progress_ms": 1000, "currently_playing_type": "track", "item": {
    "name": "Déjà\x1b[31m\nVu", "duration_ms": 200000, "album": {"name": "Album"},
    "artists": [{"name": "A"}, {"name": "日本"}]}}


class Fake(BaseHTTPRequestHandler):
    replies, seen = [], []

    def handle_one(self):
        body = self.rfile.read(int(self.headers.get("Content-Length", 0))).decode()
        self.seen.append((self.path, self.headers.get("Authorization"), dict(urllib.parse.parse_qsl(body))))
        status, data, headers = self.replies.pop(0)
        raw = b"" if data is None else json.dumps(data).encode()
        self.send_response(status)
        for k, v in headers.items():
            self.send_header(k, v)
        if status != 204:
            self.send_header("Content-Length", str(len(raw)))
        self.end_headers()
        self.wfile.write(raw)

    do_GET = do_POST = handle_one

    def log_message(self, *_):
        pass


class Tests(unittest.TestCase):
    def setUp(self):
        self.server = HTTPServer(("127.0.0.1", 0), Fake)
        threading.Thread(target=self.server.serve_forever, args=(0.01,), daemon=True).start()
        self.addCleanup(self.server.server_close)
        self.addCleanup(self.server.shutdown)
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        mod.API = mod.ACCOUNTS = mod.LRCLIB = f"http://127.0.0.1:{self.server.server_port}"
        mod.TOKEN_FILE = Path(tmp.name) / "conf/token.json"
        mod.STATE_FILE = Path(tmp.name) / "cache/state"
        Fake.replies, Fake.seen = [], []
        self.token()

    def token(self, **extra):
        mod.save_token({"client_id": "cid", "access_token": "old", "refresh_token": "r1",
                        "expires_at": time.time() + 999, **extra})

    def reply(self, status, data=None, **headers):
        Fake.replies.append((status, data, {k.replace("_", "-"): v for k, v in headers.items()}))

    def test_track(self):
        self.reply(200, TRACK)
        state, delay = mod.poll()
        self.assertEqual((state["status"], state["playing"], state["artist"], delay), ("ok", 1, "A, 日本", 5))
        mod.write_state(state)
        text = mod.STATE_FILE.read_text(encoding="utf-8")
        self.assertIn("title=Déjà [31m Vu\n", text)
        self.assertNotIn("\x1b", text)
        self.assertIn("heartbeat_ms=", text)
        self.assertEqual(Fake.seen[0][1], "Bearer old")

    def test_polls_early_at_track_end(self):
        self.reply(200, {**TRACK, "progress_ms": 198000})
        self.assertEqual(mod.poll()[1], 3)

    def test_paused_idle_ad_episode(self):
        self.reply(200, {**TRACK, "is_playing": False})
        self.assertEqual(mod.poll()[0]["playing"], 0)
        self.reply(204)
        self.assertEqual(mod.poll()[0]["status"], "idle")
        self.reply(200, {"is_playing": True, "item": None, "currently_playing_type": "ad"})
        self.assertEqual(mod.poll()[0]["title"], "Advertisement")
        self.reply(200, {"is_playing": True, "progress_ms": 1, "item": {
            "name": "Ep", "duration_ms": 9000, "show": {"name": "Show"}}})
        self.assertEqual(mod.poll()[0]["artist"], "Show")

    def test_expired_access_token_refreshes_and_stores_rotated_token(self):
        self.token(expires_at=0)
        self.reply(200, {"access_token": "new", "expires_in": 3600, "refresh_token": "r2"})
        self.reply(204)
        mod.poll()
        self.assertEqual(Fake.seen[0][2], {"grant_type": "refresh_token", "refresh_token": "r1", "client_id": "cid"})
        self.assertEqual(Fake.seen[1][1], "Bearer new")
        self.assertEqual(mod.load_token()["refresh_token"], "r2")
        self.assertEqual(stat.S_IMODE(mod.TOKEN_FILE.stat().st_mode), 0o600)

    def test_401_refreshes_once_and_keeps_unrotated_token(self):
        self.reply(401, {"error": {"message": "expired"}})
        self.reply(200, {"access_token": "new"})
        self.reply(401, {"error": {"message": "still bad"}})
        state, _ = mod.poll()
        self.assertEqual(state["message"], "Spotify HTTP 401: still bad")
        self.assertEqual(mod.load_token()["refresh_token"], "r1")

    def test_dead_login(self):
        self.token(expires_at=0)
        self.reply(400, {"error": "invalid_grant"})
        self.assertEqual(mod.poll()[0]["status"], "login_needed")
        self.assertEqual(mod.load_token(), {"client_id": "cid"})
        self.assertEqual(mod.poll()[0]["status"], "login_needed")  # makes no request
        self.assertEqual(len(Fake.seen), 1)

    def test_rate_limit_and_forbidden(self):
        self.reply(429, {}, Retry_After="77")
        self.assertEqual(mod.poll()[1], 77)
        self.reply(403, {"error": {"status": 403, "message": "Premium required"}})
        self.assertIn("403: Premium required", mod.poll()[0]["message"])

    @unittest.skipIf(mod.Image is None, "Pillow is not installed")
    def test_cover_colors(self):
        def cover(*halves):
            img = mod.Image.new("RGB", (64, 64), halves[0])
            img.paste(halves[-1], (0, 0, 64, 24))
            out = io.BytesIO()
            img.save(out, "JPEG")
            return out.getvalue()

        def rgb(text):
            return [int(text[i:i + 2], 16) for i in (1, 3, 5)]

        first, second = map(rgb, mod.cover_colors(cover((150, 10, 10), (10, 20, 160))))
        self.assertEqual((first.index(max(first)), second.index(max(second))), (0, 2))
        first, second = map(rgb, mod.cover_colors(cover((0, 90, 0))))
        self.assertEqual((first.index(max(first)), second.index(max(second))), (1, 1))
        self.assertGreaterEqual(max(first) + min(first), 278)  # dark covers are lightened
        self.assertEqual(mod.cover_colors(cover((0, 0, 0), (255, 255, 255))), ("#a0a0a0", "#e0e0e0"))

    def test_cover_download(self):
        images = [{"url": "big", "width": 640}, {"url": f"{mod.API}/small", "width": 64}]
        mod.colors_cache.clear()
        with mock.patch.object(mod, "Image", object()), \
                mock.patch.object(mod, "cover_colors", return_value=("#111111", "#222222")):
            self.reply(500, {})
            self.assertEqual(mod.accent(images), {})
            self.reply(200, {})
            for _ in range(2):  # the second time is cached
                self.assertEqual(mod.accent(images), {"accent": "#111111", "accent2": "#222222"})
        self.assertEqual([(s[0], s[1]) for s in Fake.seen], [("/small", None)] * 2)
        with mock.patch.object(mod, "Image", None):
            self.assertEqual(mod.accent(images), {})

    SONG = {"title": "Song - Tamil", "artists": ["Composer", "Singer"], "album": "Film", "duration_ms": 200000}

    def test_parse_lrc(self):
        self.assertEqual(mod.parse_lrc("[ar:x]\n[00:05.5]b\n[00:01.25][01:00]a [x]\n[00:07.00]\njunk"),
                         [(1250, "a [x]"), (5500, "b"), (7000, ""), (60000, "a [x]")])
        self.assertEqual(mod.parse_lrc("[offset:+500]\n[00:02.000]a"), [(1500, "a")])

    def test_lyrics_exact(self):
        self.reply(200, {"syncedLyrics": "[00:01.00]a"})
        self.assertEqual(mod.find_lyrics(self.SONG), [(1000, "a")])
        self.assertIn("duration=200", Fake.seen[0][0])
        self.assertIsNone(Fake.seen[0][1])  # no Spotify token for lrclib

    def test_lyrics_search_filters_and_prefers_album(self):
        def hit(text, **changes):
            return {"syncedLyrics": f"[00:01.00]{text}", "duration": 200, "artistName": "singer",
                    "albumName": "Other", **changes}
        self.reply(404, {})
        self.reply(200, [hit("length", duration=230), hit("artist", artistName="Nobody"), hit("x", syncedLyrics=None)])
        self.reply(200, [hit("other"), hit("right", albumName="FILM", duration=202)])
        self.assertEqual(mod.find_lyrics(self.SONG), [(1000, "right")])

    def test_lyrics_none_falls_back_to_short_title(self):
        self.reply(404, {})
        for _ in range(4):
            self.reply(200, [])
        self.assertEqual(mod.find_lyrics(self.SONG), [])
        self.assertIn("track_name=Song&", Fake.seen[3][0])

    def test_lyrics_cached_and_retried(self):
        lyrics, state = mod.Lyrics(), {"_song": self.SONG}
        self.reply(500, {})
        with mock.patch.object(mod.sys, "stderr", io.StringIO()):
            self.assertFalse(lyrics.update(state))
        self.assertFalse(lyrics.update(state))  # waits before trying again
        self.assertEqual(len(Fake.seen), 1)
        lyrics.retry = 0
        self.reply(200, {"syncedLyrics": "[00:01.00]\u0d28\u0d4d\u200d"})
        self.assertTrue(lyrics.update(state))
        again = {"_song": self.SONG}
        lyrics.attach(again)
        self.assertFalse(lyrics.update(again))
        mod.write_state(again)
        text = mod.STATE_FILE.read_text(encoding="utf-8")
        self.assertIn("lyrics=ok\nline=1000 \u0d28\u0d4d\u200d\n", text)
        self.assertNotIn("_song", text)
        other = {"_song": {**self.SONG, "title": "Next"}}
        lyrics.attach(other)
        self.assertNotIn("_lyrics", other)

    def test_offline(self):
        mod.API = "http://127.0.0.1:1"
        self.assertIn("Cannot reach", mod.poll()[0]["message"])

    def login(self, change=lambda url: url):
        printed = []

        def answer(prompt):
            if prompt.startswith("Client ID"):
                return "cid2"
            url = next(p for p in printed if "/authorize?" in p)
            q = dict(urllib.parse.parse_qsl(urllib.parse.urlsplit(url).query))
            self.challenge = q["code_challenge"]
            return change(f"{q['redirect_uri']}?code=abc&state={q['state']}")

        with mock.patch("builtins.input", answer), \
                mock.patch("builtins.print", lambda *a, **k: printed.append(" ".join(a))):
            mod.login()

    def test_login(self):
        self.reply(200, {"access_token": "a", "expires_in": 3600, "refresh_token": "r"})
        self.login()
        sent = Fake.seen[0][2]
        self.assertEqual((sent["code"], sent["client_id"]), ("abc", "cid2"))
        digest = mod.hashlib.sha256(sent["code_verifier"].encode()).digest()
        self.assertEqual(mod.base64.urlsafe_b64encode(digest).rstrip(b"=").decode(), self.challenge)
        self.assertEqual(mod.load_token()["refresh_token"], "r")

    def test_login_rejects_wrong_state(self):
        with self.assertRaises(SystemExit):
            self.login(lambda url: url + "x")
        self.assertEqual(Fake.seen, [])

    def test_run_only_polls_while_btop_runs(self):
        class Stop(Exception):
            pass
        self.reply(204)
        with mock.patch.object(mod, "btop_running", side_effect=[False, True, True, Stop]), \
                mock.patch.object(mod.time, "sleep"):
            with self.assertRaises(Stop):
                mod.run()
        self.assertEqual(len(Fake.seen), 1)
        self.assertIn("status=idle", mod.STATE_FILE.read_text())


if __name__ == "__main__":
    unittest.main()
