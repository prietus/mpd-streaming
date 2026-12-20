// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#pragma once

#include <nlohmann/json_fwd.hpp>

#include <string>
#include <string_view>
#include <utility>
#include <vector>

/**
 * The things about which Tidal knows more than what fits into the
 * tags of a song.
 */
enum class TidalInfoType {
	ALBUM,
	ARTIST,
	TRACK,
	LYRICS,
};

/**
 * What Tidal knows about an album, an artist or a track: a list of
 * names and values, in the order in which they are sent to the
 * client.  A name may occur more than once.  No value contains a
 * newline character, and only the lines of lyrics may be empty.
 */
using TidalInfo = std::vector<std::pair<std::string_view, std::string>>;

/**
 * Remove the links to albums and artists from one of Tidal's texts:
 * "[wimpLink artistId="55"]Miles Davis[/wimpLink]" becomes "Miles
 * Davis".
 */
std::string
StripTidalLinks(std::string_view text);

/**
 * @param j the response of "/albums/ID"
 * @param review the response of "/albums/ID/review"; may be "null"
 */
TidalInfo
ParseTidalAlbumInfo(const nlohmann::json &j, const nlohmann::json &review);

/**
 * @param j the response of "/artists/ID"
 * @param bio the response of "/artists/ID/bio"; may be "null"
 * @param similar the response of "/artists/ID/similar"; may be "null"
 */
TidalInfo
ParseTidalArtistInfo(const nlohmann::json &j, const nlohmann::json &bio,
		     const nlohmann::json &similar);

/**
 * @param j the response of "/tracks/ID"
 * @param credits the response of "/tracks/ID/credits"; may be "null"
 */
TidalInfo
ParseTidalTrackInfo(const nlohmann::json &j, const nlohmann::json &credits);

/**
 * @param j the response of "/tracks/ID/lyrics"
 */
TidalInfo
ParseTidalLyrics(const nlohmann::json &j);
