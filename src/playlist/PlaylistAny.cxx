// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#include "LocateUri.hxx"
#include "PlaylistAny.hxx"
#include "PlaylistStream.hxx"
#include "PlaylistMapper.hxx"
#include "SongEnumerator.hxx"
#include "MemorySongEnumerator.hxx"
#include "db/Features.hxx" // for ENABLE_DATABASE
#include "input/Features.h" // for ENABLE_TIDAL, ENABLE_QOBUZ

#if defined(ENABLE_DATABASE) && defined(ENABLE_TIDAL)
#include "db/plugins/tidal/Catalog.hxx"
#include "db/plugins/tidal/Glue.hxx"
#include "db/plugins/tidal/Playlists.hxx"
#endif

#if defined(ENABLE_DATABASE) && defined(ENABLE_QOBUZ)
#include "db/plugins/qobuz/Catalog.hxx"
#include "db/plugins/qobuz/Glue.hxx"
#include "db/plugins/qobuz/Playlists.hxx"
#endif

#include <utility> // for std::unreachable()

#if defined(ENABLE_DATABASE) && defined(ENABLE_TIDAL)

static std::unique_ptr<SongEnumerator>
OpenTidalPlaylist(std::string_view name)
{
	std::forward_list<DetachedSong> songs;
	auto i = songs.before_begin();
	for (auto &track : LoadTidalPlaylist(*GetTidalCatalog(), name))
		i = songs.emplace_after(i, std::move(track.uri),
					std::move(track.tag));

	return std::make_unique<MemorySongEnumerator>(std::move(songs));
}

#endif

#if defined(ENABLE_DATABASE) && defined(ENABLE_QOBUZ)

static std::unique_ptr<SongEnumerator>
OpenQobuzPlaylist(std::string_view name)
{
	std::forward_list<DetachedSong> songs;
	auto i = songs.before_begin();
	for (auto &track : LoadQobuzPlaylist(*GetQobuzCatalog(), name))
		i = songs.emplace_after(i, std::move(track.uri),
					std::move(track.tag));

	return std::make_unique<MemorySongEnumerator>(std::move(songs));
}

#endif

std::unique_ptr<SongEnumerator>
playlist_open_any(const LocatedUri &located_uri,
#ifdef ENABLE_DATABASE
		  Storage *storage,
#endif
		  const PlaylistDirectory *stored_playlists,
		  Mutex &mutex)
{
	switch (located_uri.type) {
	case LocatedUri::Type::ABSOLUTE:
		return playlist_open_remote(located_uri.canonical_uri, mutex);

	case LocatedUri::Type::PATH:
		return playlist_open_path(located_uri.path, mutex);

	case LocatedUri::Type::RELATIVE:
#if defined(ENABLE_DATABASE) && defined(ENABLE_TIDAL)
		if (IsTidalPlaylist(located_uri.canonical_uri))
			return OpenTidalPlaylist(located_uri.canonical_uri);
#endif

#if defined(ENABLE_DATABASE) && defined(ENABLE_QOBUZ)
		if (IsQobuzPlaylist(located_uri.canonical_uri))
			return OpenQobuzPlaylist(located_uri.canonical_uri);
#endif

		return playlist_mapper_open(located_uri.canonical_uri,
#ifdef ENABLE_DATABASE
					    storage,
#endif
					    stored_playlists,
					    mutex);
	}

	std::unreachable();
}
