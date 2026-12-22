# MPD with Qobuz

This fork adds two things for Qobuz to MPD:

- the *input* plugin `qobuz` (which MPD already had) can use the
  session of a user who logged in with a browser, and plays up to
  24 bit / 192 kHz
- a *database* plugin which allows any MPD client to browse and search
  Qobuz, alone or together with your local music (and with
  [Tidal](../tidal/README.md))

You need a paid Qobuz subscription.  The plugins use an API which Qobuz
does not offer to the public, with the application id of Qobuz's own web
player, and may stop working at any time.  This is not affiliated with
Qobuz or with the MPD project; please check whether Qobuz's terms of
use allow this in your case.

## 1. Build

Build MPD as described in the [guide for Tidal](../tidal/README.md#1-build);
the `meson setup` command there enables Qobuz as well
(`-Dqobuz=enabled`).  Qobuz needs libcurl and FFmpeg (or libgcrypt).

## 2. Log in to Qobuz

This is needed before MPD is started for the first time.  Only this
script needs Python (3.10 or newer, no additional packages); MPD itself
does not.

    python3 contrib/qobuz-login.py ~/.config/mpd/qobuz.json

Your browser opens Qobuz's own sign-in page.  Log in there; the browser
then comes back to a page of the script which says "You are logged in",
and the script writes the session file.  Your password is only typed
into Qobuz's page.

If the browser is on another computer (e.g. MPD runs on a server), use

    python3 contrib/qobuz-login.py --paste ~/.config/mpd/qobuz.json

open the printed address in any browser, log in, and paste the address
of the page where you end up (the browser fails to open it; this is
expected).

The script reads the application id and the secrets which the API
demands from Qobuz's web player each time it runs; they are not part of
this fork.  If Qobuz changes its web player, the script may need to be
adapted.

The file `qobuz.json` gives access to your account: do not share it.
MPD does not renew the session.  If MPD says "Qobuz has rejected the
session; please log in again", run the script again and restart MPD.

## 3. Configure

Copy [mpd.conf](mpd.conf) to `~/.config/mpd/mpd.conf` and adapt it,
especially `music_directory` and `audio_output`:

    mkdir -p ~/.config/mpd/playlists
    cp contrib/qobuz/mpd.conf ~/.config/mpd/

If you already have a configuration file (e.g. the one for Tidal), copy
only the `input` block and add `qobuz_directory "Qobuz"` to the
`database` block; `db_file` must not be set.

## 4. Run

    output/release/mpd --no-daemon --stderr ~/.config/mpd/mpd.conf

Then use any MPD client.  The directory `Qobuz` contains your favorite
albums, artists and tracks, your playlists, and in `Discover` some of
Qobuz's lists (new releases, press awards, ...) and its playlists,
sorted into the same categories as in Qobuz's applications.
Searches include the whole Qobuz catalog, and clients which show covers
get them from Qobuz.  After changing your favorites in the Qobuz app,
use the "update" function of the client to see them immediately.

Your playlists are also stored playlists (`Qobuz: name`), and those
which you have made can be edited from the client: add, remove and
move songs, rename them, and save the queue as a new one.  The stored
playlist `Qobuz Favorites` contains your favorite tracks; adding a song
to it makes it a favorite.  Clients which know the command
`qobuzfavorite` can also add and remove favorite albums and artists.

More details are in the [plugin reference](../../doc/plugins.rst)
(search for "qobuz").
