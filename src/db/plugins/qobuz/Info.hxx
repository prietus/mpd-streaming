// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#pragma once

#include <nlohmann/json_fwd.hpp>

#include <string>
#include <string_view>
#include <utility>
#include <vector>

/**
 * The things about which Qobuz knows more than what fits into the
 * tags of a song.
 */
enum class QobuzInfoType {
	ALBUM,
	ARTIST,
	TRACK,
};

/**
 * What Qobuz knows about an album, an artist or a track: a list of
 * names and values, in the order in which they are sent to the
 * client.  A name may occur more than once.  No value is empty, and
 * none contains a newline character.
 */
using QobuzInfo = std::vector<std::pair<std::string_view, std::string>>;

/**
 * Convert one of Qobuz's texts (which may contain HTML markup) to
 * plain text.
 *
 * @return the paragraphs; none of them is empty
 */
std::vector<std::string>
QobuzHtmlToText(std::string_view html);

/**
 * @param j the response of "album/get"
 */
QobuzInfo
ParseQobuzAlbumInfo(const nlohmann::json &j);

/**
 * @param j the response of "artist/get"
 * @param similar the response of "artist/getSimilarArtists"; may be
 * "null"
 */
QobuzInfo
ParseQobuzArtistInfo(const nlohmann::json &j, const nlohmann::json &similar);

/**
 * @param j the response of "track/get"
 */
QobuzInfo
ParseQobuzTrackInfo(const nlohmann::json &j);
