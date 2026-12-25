# Spotify box for btop

Shows what your Spotify account is playing on any device, in a box to
the left of `cpu`. It moves to the bottom if the terminal is narrower than 96 columns
or `cpu` is hidden.
Everything here runs on the machine that runs btop. Nothing is installed on the
device that plays the music.

`btop-spotify` asks Spotify what is playing (only while btop is running) and
writes it to `~/.cache/btop-spotify/state`. btop only displays that file.

## 1. Build btop

Needs Linux, git, make and GCC 14 or newer. From the repository root:

    make
    make install PREFIX="$HOME/.local"

If GCC 14 is installed next to an older default, use `make CXX=g++-14`.

This leaves a btop installed by your package manager alone. Start the new one
with `~/.local/bin/btop`.

## 2. Create a Spotify app

At <https://developer.spotify.com/dashboard>, create an app with **Web API**
ticked and this exact redirect URI:

    http://127.0.0.1:8888/callback

Copy its Client ID. The client secret is not needed.

## 3. Log in

    install -Dm755 contrib/spotify/btop-spotify ~/.local/bin/btop-spotify
    ~/.local/bin/btop-spotify login
    ~/.local/bin/btop-spotify once

Open the printed link in a browser on any computer. After you approve it, the
browser fails to load a `127.0.0.1` page. Copy that page's address from the
address bar and paste it into the terminal.

For a box in the colours of the album cover, also run `sudo apt install python3-pil`
(Pillow). Without it, the box uses the btop theme.

Lyrics come from [LRCLIB](https://lrclib.net), a free community site. It receives the
title, artist, album and length of each song you play while btop is open, but nothing
about your Spotify account. Some songs are missing or slightly out of sync there.

Lyrics in Malayalam, Tamil, Hindi and other scripts need a font on the computer that
shows the terminal. For the server's own screen: `sudo apt install fonts-noto-core`.

## 4. Keep it running

    install -Dm644 contrib/spotify/btop-spotify.service ~/.config/systemd/user/btop-spotify.service
    systemctl --user daemon-reload
    systemctl --user enable --now btop-spotify

Without systemd, keep `btop-spotify run` open in tmux instead.

If btop stays open in tmux after you log out, also run `sudo loginctl enable-linger $USER`.

## 5. Show the box

Press `S` (shift + s) in btop. The choice is saved when btop exits. Press it again
if the box disappears after switching presets with `p` or running the original
btop, which shares the same config file.

## Troubleshooting

- **Waiting for the btop-spotify helper:** see `systemctl --user status btop-spotify`.
  btop and the helper must run as the same user, so `sudo btop` does not find it.
- **Not logged in:** Spotify ends every login after 6 months. Run `btop-spotify login` again.
- **Spotify HTTP 403:** the app owner needs Spotify Premium, and the account must be
  allowed to use the app in the dashboard.

Tests for the helper: `python3 contrib/spotify/test_btop_spotify.py`
