// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#pragma once

#include <string>
#include <string_view>

struct LightSong;
class SongFilter;
class StringFilter;

/**
 * The parts of a #SongFilter which can be translated to requests to
 * Qobuz.  It may describe more songs than the filter does; use
 * MatchQobuzSong() to check each one.
 *
 * The pointers refer to the #SongFilter.
 */
struct QobuzQuery {
	/**
	 * Find a specific track.
	 */
	std::string_view track_id;

	/**
	 * Find a specific album (tag "QOBUZ_ALBUMID").
	 */
	std::string_view album_id;

	/**
	 * Find the albums of a specific artist (tag "QOBUZ_ARTISTID").
	 */
	std::string_view artist_id;

	/**
	 * Is it known that nothing from Qobuz matches?  This is the
	 * case if the filter asks for songs without a Qobuz id, which
	 * is how clients ask for the songs which are not from Qobuz,
	 * and if it asks for songs with a Tidal id.
	 */
	bool impossible = false;

	/**
	 * Match the exact artist name.
	 */
	const StringFilter *artist = nullptr;

	/**
	 * Match the album title.
	 */
	const StringFilter *album = nullptr;

	/**
	 * Does the filter look for a song title (or for any tag)?
	 */
	bool has_title = false;

	/**
	 * A text for Qobuz's full text search.
	 */
	std::string text;

	explicit QobuzQuery(const SongFilter &filter) noexcept;
};

/**
 * Like SongFilter::Match(), but adapted to this plugin:
 *
 * - "base" is ignored, because song URIs are not inside the directory
 *   which contains them (the caller is responsible for that)
 *
 * - "any contains" looks for all words individually, e.g. "eagles
 *   hotel" matches even though one is the artist and the other one is
 *   in the title
 */
[[gnu::pure]]
bool
MatchQobuzSong(const SongFilter *filter, const LightSong &song) noexcept;
