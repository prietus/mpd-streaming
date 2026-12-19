// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#include "QobuzJson.hxx"
#include "tag/Builder.hxx"
#include "tag/Tag.hxx"
#include "util/CharUtil.hxx"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>

using std::string_view_literals::operator""sv;

namespace QobuzJson {

[[gnu::pure]]
std::string_view
GetString(const nlohmann::json &j, std::string_view name) noexcept
{
	const auto i = j.find(name);
	return i != j.end() && i->is_string()
		? std::string_view{i->get_ref<const std::string &>()}
		: std::string_view{};
}

[[gnu::pure]]
const nlohmann::json *
GetObject(const nlohmann::json &j, std::string_view name) noexcept
{
	const auto i = j.find(name);
	return i != j.end() && i->is_object()
		? &*i
		: nullptr;
}

[[gnu::pure]]
unsigned
GetUnsigned(const nlohmann::json &j, std::string_view name) noexcept
{
	const auto i = j.find(name);
	return i != j.end() && i->is_number_unsigned()
		? i->get<unsigned>()
		: 0;
}

/**
 * Ids are numbers in some objects and strings in other ones.
 */
std::string
GetId(const nlohmann::json &j)
{
	const auto i = j.find("id"sv);
	if (i == j.end())
		return {};

	if (i->is_string())
		return i->get<std::string>();

	if (i->is_number_integer())
		return std::to_string(i->get<std::int64_t>());

	return {};
}

/**
 * The name of an artist is a string in some objects and an object in
 * other ones.
 */
[[gnu::pure]]
std::string_view
GetName(const nlohmann::json &j) noexcept
{
	const auto i = j.find("name"sv);
	if (i == j.end())
		return {};

	if (i->is_string())
		return i->get_ref<const std::string &>();

	if (i->is_object())
		return GetString(*i, "display"sv);

	return {};
}

/**
 * Look up a flag which is a member of the object itself or of its
 * "rights" object, depending on the request.
 */
[[gnu::pure]]
static bool
GetRight(const nlohmann::json &j, std::string_view name,
	 bool default_value) noexcept
{
	if (const auto i = j.find(name); i != j.end() && i->is_boolean())
		return i->get<bool>();

	if (const auto *rights = GetObject(j, "rights"sv))
		if (const auto i = rights->find(name);
		    i != rights->end() && i->is_boolean())
			return i->get<bool>();

	return default_value;
}

[[gnu::pure]]
bool
IsStreamable(const nlohmann::json &j) noexcept
{
	return j.is_object() && GetRight(j, "streamable"sv, true);
}

[[gnu::pure]]
bool
IsHires(const nlohmann::json &j) noexcept
{
	return GetRight(j, "hires_streamable"sv, false);
}

/**
 * The title of an album or a track, with its version (e.g. "Remastered")
 * if there is one.
 */
std::string
GetTitle(const nlohmann::json &j)
{
	std::string title{GetString(j, "title"sv)};

	if (const auto version = GetString(j, "version"sv);
	    !version.empty() && title.find(version) == title.npos)
		title += fmt::format(" ({})"sv, version);

	return title;
}

/**
 * Returns the release date (YYYY-MM-DD) of an album or a track, or an
 * empty string.
 */
[[gnu::pure]]
std::string_view
GetDate(const nlohmann::json &j) noexcept
{
	auto date = GetString(j, "release_date_original"sv);
	if (date.empty())
		if (const auto *dates = GetObject(j, "dates"sv))
			date = GetString(*dates, "original"sv);

	return date.size() == 10 &&
		std::all_of(date.begin(), date.end(), [](char ch){
			return IsDigitASCII(ch) || ch == '-';
		})
		? date
		: std::string_view{};
}

Tag
MakeTrackTag(const nlohmann::json &j, const nlohmann::json *album)
{
	if (album == nullptr)
		album = GetObject(j, "album"sv);

	TagBuilder b;

	if (const auto i = j.find("duration"sv);
	    i != j.end() && i->is_number_unsigned())
		b.SetDuration(SignedSongTime::FromS(i->get<unsigned>()));

	if (const auto title = GetTitle(j); !title.empty())
		b.AddItem(TAG_TITLE, title);

	if (const auto work = GetString(j, "work"sv); !work.empty())
		b.AddItem(TAG_WORK, work);

	std::string_view album_artist;
	if (album != nullptr) {
		if (const auto *artist = GetObject(*album, "artist"sv))
			album_artist = GetName(*artist);
	}

	std::string_view artist = album_artist;
	if (const auto *performer = GetObject(j, "performer"sv))
		if (const auto name = GetName(*performer); !name.empty())
			artist = name;

	if (!artist.empty())
		b.AddItem(TAG_ARTIST, artist);

	if (album != nullptr) {
		if (const auto title = GetTitle(*album); !title.empty())
			b.AddItem(TAG_ALBUM, title);

		if (!album_artist.empty())
			b.AddItem(TAG_ALBUM_ARTIST, album_artist);

		if (const auto *genre = GetObject(*album, "genre"sv))
			if (const auto name = GetString(*genre, "name"sv);
			    !name.empty())
				b.AddItem(TAG_GENRE, name);

		if (const auto *label = GetObject(*album, "label"sv))
			if (const auto name = GetString(*label, "name"sv);
			    !name.empty())
				b.AddItem(TAG_LABEL, name);
	}

	if (const auto *composer = GetObject(j, "composer"sv))
		if (const auto name = GetName(*composer); !name.empty())
			b.AddItem(TAG_COMPOSER, name);

	auto date = album != nullptr ? GetDate(*album) : std::string_view{};
	if (date.empty())
		date = GetDate(j);
	if (!date.empty())
		b.AddItem(TAG_DATE, date);

	if (const auto n = GetUnsigned(j, "track_number"sv); n > 0)
		b.AddItem(TAG_TRACK, fmt::format("{}"sv, n));

	if (const auto n = GetUnsigned(j, "media_number"sv); n > 0)
		b.AddItem(TAG_DISC, fmt::format("{}"sv, n));

	/* this lets clients tell these songs from local ones; it is
	   not metadata from Qobuz */
	b.AddItemUnchecked(TAG_COMMENT,
			   IsHires(j) ? "QOBUZ HI-RES"sv : "QOBUZ"sv);

	/* the ids allow clients to find exactly this album (there may
	   be several editions with the same title) and its main
	   artist; like the comment, they are added even if these
	   tags are disabled, because clients depend on them */
	if (album != nullptr) {
		if (const auto id = GetId(*album); !id.empty())
			b.AddItemUnchecked(TAG_QOBUZ_ALBUMID, id);

		if (const auto *main_artist = GetObject(*album, "artist"sv))
			if (const auto id = GetId(*main_artist); !id.empty())
				b.AddItemUnchecked(TAG_QOBUZ_ARTISTID, id);
	}

	return b.Commit();
}

} // namespace QobuzJson
