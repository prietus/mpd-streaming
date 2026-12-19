// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#pragma once

#include <string>
#include <string_view>

struct LightSong;
class SongFilter;
class StringFilter;

/**
 * Extract the track id from a "tidal://track/ID" URI.
 *
 * @return the id or an empty string if the URI is malformed
 */
[[gnu::pure]]
std::string_view
ParseTidalTrackUri(std::string_view uri) noexcept;

/**
 * Is this a valid id of a track, an album or an artist?
 */
[[gnu::pure]]
bool
IsTidalId(std::string_view s) noexcept;

/**
 * Is this the id of a mix (a hexadecimal number) which can be
 * inserted into a URL?
 */
[[gnu::pure]]
bool
IsTidalMixId(std::string_view s) noexcept;

/**
 * The parts of a #SongFilter which can be translated to requests to
 * the Tidal API.  It may describe more songs than the filter does;
 * use MatchTidalSong() to check each one.
 *
 * The pointers refer to the #SongFilter.
 */
struct TidalQuery {
	/**
	 * Find a specific track.
	 */
	std::string_view track_id;

	/**
	 * Find a specific album (tag "TIDAL_ALBUMID").
	 */
	std::string_view album_id;

	/**
	 * Find the albums of a specific artist (tag "TIDAL_ARTISTID").
	 */
	std::string_view artist_id;

	/**
	 * Is it known that nothing from Tidal matches?  This is the
	 * case if the filter asks for songs without a Tidal id, which
	 * is how clients ask for the songs which are not from Tidal,
	 * and if it asks for songs with a Qobuz id.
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
	 * A text for Tidal's full text search.
	 */
	std::string text;

	explicit TidalQuery(const SongFilter &filter) noexcept;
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
MatchTidalSong(const SongFilter *filter, const LightSong &song) noexcept;
