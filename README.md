# Music Player Daemon, with Tidal and Qobuz

This is a fork of the [Music Player Daemon](https://github.com/MusicPlayerDaemon/MPD)
which can play, browse and search the streaming services Tidal and
Qobuz from any MPD client, alone or together with local music.

## What it adds

- **Playback**: songs from Tidal and Qobuz in lossless quality, up to
  24 bit / 192 kHz, with seeking, as `tidal://track/ID` and
  `qobuz://track/ID`.
- **Library**: each service is a directory next to your local music,
  with your favorite albums, artists and tracks, your playlists, the
  albums of any artist, and the services' own lists (new releases,
  mixes, editorial pages).
- **Search**: the search of your client covers the whole catalog of
  both services, together with your local music.
- **Covers and tags**: album covers for clients which show them, and a
  `comment` tag (`TIDAL`, `TIDAL HI-RES`, `QOBUZ`, `QOBUZ HI-RES`) to
  tell these songs from local ones.
- **Playlists and favorites**: your playlists at both services are
  stored playlists which can be edited from the client, and favorites
  can be added and removed.

While MPD waits for a streaming service, other clients are not blocked.

You need a paid subscription of the service.  Both are used through
interfaces which they do not offer to the public and which may stop
working at any time; please check whether their terms of use allow
this in your case.

## Build

    git clone https://github.com/prietus/mpd-streaming.git
    cd mpd-streaming
    meson setup output/release --buildtype=debugoptimized -Db_ndebug=true -Dtidal=enabled -Dqobuz=enabled -Did3tag=enabled
    ninja -C output/release

The dependencies are listed in the
[guide for Tidal](contrib/tidal/README.md#1-build).

On Arch Linux, the AUR package `mpd-streaming-git` does this.  On
Debian 13, build a package which replaces Debian's `mpd`:

    sudo apt build-dep ./
    dpkg-buildpackage -b -us -uc
    sudo apt install ../mpd-streaming_*.deb

It installs the two login scripts as `mpd-tidal-login` and
`mpd-qobuz-login`; see [debian/README.Debian](debian/README.Debian).

## Log in

Do this once for each service, before MPD is started, as the user who
runs MPD.  Each script writes a session file which gives access to
your account: do not share it.

**Tidal** (needs the Python package `tidalapi`):

    python3 contrib/tidal-login.py --pkce ~/.config/mpd/tidal.json

Open the printed address, log in, and paste the address of the error
page where you end up (this is expected).

**Qobuz** (needs only Python):

    python3 contrib/qobuz-login.py ~/.config/mpd/qobuz.json

Your browser opens Qobuz's sign-in page; after you have logged in, the
script writes the file.  If MPD runs on a machine without a browser
(e.g. you are connected to it with SSH), use `--paste` instead:

    python3 contrib/qobuz-login.py --paste ~/.config/mpd/qobuz.json

Open the printed address in a browser on any computer, log in, and
paste the address of the page where the browser ends up (it fails to
load; this is expected).

MPD renews the Tidal session by itself.  The Qobuz session is not
renewed: if MPD says that Qobuz has rejected it, log in again.

## Configure

Add this to `mpd.conf`; leave out the lines of a service you do not
use:

    input {
      plugin       "tidal"
      session_file "~/.config/mpd/tidal.json"
      # HIGH (lossy), LOSSLESS (CD quality) or HI_RES_LOSSLESS
      audioquality "HI_RES_LOSSLESS"
    }

    input {
      plugin       "qobuz"
      session_file "~/.config/mpd/qobuz.json"
      # 5 (MP3), 6 (CD quality), 7 (up to 24 bit / 96 kHz) or 27 (up to 24 bit / 192 kHz)
      format_id    "27"
    }

    music_directory "~/Music"

    database {
      plugin          "simple"
      path            "~/.config/mpd/db"
      tidal_directory "Tidal"
      qobuz_directory "Qobuz"
    }

The `database` block replaces the setting `db_file`, which must be
removed; `path` is the same kind of file.  Without local music, remove
`music_directory` and use `database { plugin "tidal" }` (or `"qobuz"`)
instead.

Restart MPD, and the directories `Tidal` and `Qobuz` appear in your
client.

### Listening statistics

MPD forgets what it has played, unless it gets a place to write it
down.  Add this line to `mpd.conf` (outside of all blocks) and restart
MPD:

    history_file "~/.config/mpd/history"

From then on, each song which is played is added to this file: when it
started, for how long it played, and its tags.  Clients which show
statistics (the most played artists, albums and songs) read it with
the command `history`; without this setting, they have nothing to
show.  The directory must exist and MPD must be allowed to write to
it.  To forget everything, delete the file.

### ncmpcpp: tell streamed songs from local ones

Each song from a streaming service has a `comment` tag which names the
service: `TIDAL`, `TIDAL HI-RES`, `QOBUZ` or `QOBUZ HI-RES`.  Local
songs have none.  An unmodified
[ncmpcpp](https://github.com/ncmpcpp/ncmpcpp) shows it as a colored
mark next to each song with these lines in `~/.config/ncmpcpp/config`:

    # "%C" is the comment tag; "$6" switches to magenta, "$9" back
    song_list_format = "{%a - }{%t}|{$8%f$9}$R{ $6[%C]$9 }{$3%l$9}"
    song_library_format = "{%n - }{%t}|{%f}$R{ $6[%C]$9}"

    # the same as a column called "Source", for the view with columns
    song_columns_list_format = "(18)[]{a} (6f)[green]{NE} (40)[white]{t|f:Title} (22)[cyan]{b} (13f)[blue]{C:Source} (7f)[magenta]{l}"

    # no placeholder for local songs, which have no such tag
    empty_tag_marker = ""

    # loading all albums of an artist can take several seconds
    mpd_connection_timeout = "30"

The mark has one color for both services, because ncmpcpp cannot
choose a color by the value of a tag; its text says which service it
is.  The colors are numbers from 1 to 8: black, red, green, yellow,
blue, magenta, cyan, white.  The complete example is
[contrib/tidal/ncmpcpp.conf](contrib/tidal/ncmpcpp.conf).

## More

- [guide for Tidal](contrib/tidal/README.md) and
  [guide for Qobuz](contrib/qobuz/README.md), with example
  configurations
- [plugin reference](doc/plugins.rst) (search for "tidal" and "qobuz")

This fork is not affiliated with the MPD project, with Tidal or with
Qobuz.  Please do not report problems with these features to the MPD
project.  The rest of this file is the original one.

# Music Player Daemon

http://www.musicpd.org

A daemon for playing music of various formats.  Music is played through the 
server's audio device.  The daemon stores info about all available music, 
and this info can be easily searched and retrieved.  Player control, info
retrieval, and playlist management can all be managed remotely.

For basic installation instructions
[read the manual](https://www.musicpd.org/doc/user/install.html).

# Users

- [Manual](https://mpd.readthedocs.io/en/stable/user.html), or see `/usr/share/doc/mpd/html` in your installation
- [Forum](https://github.com/MusicPlayerDaemon/MPD/discussions)
- [IRC](ircs://irc.libera.chat:6697/#mpd)
- [Bug tracker](https://github.com/MusicPlayerDaemon/MPD/issues/)

# Developers

- [Protocol specification](https://mpd.readthedocs.io/en/latest/protocol.html)
- [Developer manual](https://mpd.readthedocs.io/en/latest/developer.html)

# Contributing

- [Developer manual](https://mpd.readthedocs.io/en/latest/developer.html)

# Legal

MPD is released under the
[GNU General Public License version 2](https://www.gnu.org/licenses/gpl-2.0.txt),
which is distributed in the COPYING file.
