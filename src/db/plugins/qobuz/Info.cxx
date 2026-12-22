// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#include "Info.hxx"
#include "input/plugins/QobuzJson.hxx"
#include "util/HtmlToText.hxx"
#include "util/StringStrip.hxx"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>

using std::string_view_literals::operator""sv;
using namespace QobuzJson;

/**
 * Do not send more than this number of similar artists.
 */
static constexpr std::size_t MAX_SIMILAR_ARTISTS = 20;

[[gnu::const]]
static bool
IsControlChar(char ch) noexcept
{
	return static_cast<unsigned char>(ch) < 0x20 || ch == 0x7f;
}

/**
 * Add a value unless it is empty.  Characters which would break the
 * protocol are replaced.
 */
static void
Add(QobuzInfo &info, std::string_view name, std::string_view value)
{
	std::string s{value};
	std::replace_if(s.begin(), s.end(), IsControlChar, ' ');

	const auto stripped = Strip(std::string_view{s});
	if (!stripped.empty())
		info.emplace_back(name, stripped);
}

static void
AddNumber(QobuzInfo &info, std::string_view name, unsigned value)
{
	if (value > 0)
		info.emplace_back(name, fmt::format("{}"sv, value));
}

static void
AddName(QobuzInfo &info, std::string_view name,
	const nlohmann::json &j, std::string_view member)
{
	if (const auto *object = GetObject(j, member))
		Add(info, name, GetName(*object));
}

/**
 * @return the value or 0 if there is no such number
 */
[[gnu::pure]]
static double
GetNumber(const nlohmann::json &j, std::string_view name) noexcept
{
	const auto i = j.find(name);
	return i != j.end() && i->is_number()
		? i->get<double>()
		: 0;
}

/**
 * Add the best quality in which Qobuz has this album or track, in
 * the notation of the "audio" attribute of the "status" command.
 */
static void
AddAudio(QobuzInfo &info, const nlohmann::json &j)
{
	/* this is in kHz, e.g. 44.1 */
	const double rate = GetNumber(j, "maximum_sampling_rate"sv);
	const unsigned bits = GetUnsigned(j, "maximum_bit_depth"sv);
	const unsigned channels = GetUnsigned(j, "maximum_channel_count"sv);

	if (rate > 0 && rate < 4000 && bits > 0 && channels > 0)
		info.emplace_back("audio"sv,
				  fmt::format("{}:{}:{}"sv,
					      std::lround(rate * 1000),
					      bits, channels));
}

[[gnu::pure]]
static const nlohmann::json::array_t *
GetArray(const nlohmann::json &j, std::string_view name) noexcept
{
	const auto i = j.find(name);
	return i != j.end() && i->is_array()
		? &i->get_ref<const nlohmann::json::array_t &>()
		: nullptr;
}

static void
AddText(QobuzInfo &info, std::string_view name, std::string_view html)
{
	for (const auto &i : HtmlToText(html))
		Add(info, name, i);
}

/**
 * Add the main artists of an album with their ids.
 */
static void
AddAlbumArtists(QobuzInfo &info, const nlohmann::json &j)
{
	const auto add = [&info](const nlohmann::json &artist){
		const auto name = Strip(GetName(artist));
		if (name.empty())
			return;

		Add(info, "artist"sv, name);
		Add(info, "QOBUZ_ARTISTID"sv, GetId(artist));
	};

	const std::size_t old_size = info.size();

	if (const auto *artists = GetArray(j, "artists"sv)) {
		for (const auto &i : *artists) {
			if (!i.is_object())
				continue;

			const auto *roles = GetArray(i, "roles"sv);
			if (roles != nullptr &&
			    std::find(roles->begin(), roles->end(),
				      "main-artist"sv) != roles->end())
				add(i);
		}
	}

	if (info.size() == old_size)
		if (const auto *artist = GetObject(j, "artist"sv))
			add(*artist);
}

/**
 * Add the people who have made a track.  Qobuz sends them as one
 * string: "NAME, ROLE, ROLE - NAME, ROLE".
 */
static void
AddPerformers(QobuzInfo &info, std::string_view s)
{
	static constexpr auto separator = " - "sv;

	std::string buffer{s};
	std::replace_if(buffer.begin(), buffer.end(), IsControlChar, ' ');
	s = buffer;

	while (!s.empty()) {
		const auto end = s.find(separator);
		auto person = s.substr(0, end);
		s = end == s.npos
			? std::string_view{}
			: s.substr(end + separator.size());

		bool first = true;
		while (!person.empty()) {
			const auto comma = person.find(',');
			const auto value = Strip(person.substr(0, comma));
			person = comma == person.npos
				? std::string_view{}
				: person.substr(comma + 1);

			if (first) {
				if (value.empty())
					/* roles without a name */
					break;

				Add(info, "performer"sv, value);
				first = false;
			} else
				Add(info, "role"sv, value);
		}
	}
}

QobuzInfo
ParseQobuzAlbumInfo(const nlohmann::json &j)
{
	QobuzInfo info;

	Add(info, "title"sv, GetTitle(j));
	AddAlbumArtists(info, j);
	AddName(info, "composer"sv, j, "composer"sv);
	if (const auto *label = GetObject(j, "label"sv);
	    label != nullptr && !GetName(*label).empty()) {
		Add(info, "label"sv, GetName(*label));
		Add(info, "QOBUZ_LABELID"sv, GetId(*label));
	}

	AddName(info, "genre"sv, j, "genre"sv);
	Add(info, "date"sv, GetDate(j));
	Add(info, "type"sv, GetString(j, "release_type"sv));
	AddNumber(info, "tracks"sv, GetUnsigned(j, "tracks_count"sv));
	AddNumber(info, "discs"sv, GetUnsigned(j, "media_count"sv));
	AddNumber(info, "duration"sv, GetUnsigned(j, "duration"sv));
	AddAudio(info, j);
	Add(info, "upc"sv, GetString(j, "upc"sv));
	Add(info, "copyright"sv, GetString(j, "copyright"sv));

	if (const auto *awards = GetArray(j, "awards"sv))
		for (const auto &i : *awards)
			if (i.is_object())
				Add(info, "award"sv, GetString(i, "name"sv));

	if (const auto *goodies = GetArray(j, "goodies"sv)) {
		for (const auto &i : *goodies) {
			if (!i.is_object())
				continue;

			const auto url = GetString(i, "url"sv);
			if (url.starts_with("https://"sv) &&
			    url.ends_with(".pdf"sv))
				Add(info, "booklet"sv, url);
		}
	}

	if (const auto description = GetString(j, "description"sv);
	    !description.empty()) {
		Add(info, "language"sv, GetString(j, "description_language"sv));
		AddText(info, "description"sv, description);
	}

	return info;
}

QobuzInfo
ParseQobuzArtistInfo(const nlohmann::json &j, const nlohmann::json &similar)
{
	QobuzInfo info;

	Add(info, "name"sv, GetName(j));
	AddNumber(info, "albums"sv, GetUnsigned(j, "albums_count"sv));

	if (const auto *image = GetObject(j, "image"sv))
		if (const auto url = GetString(*image, "large"sv);
		    url.starts_with("https://"sv))
			Add(info, "image"sv, url);

	if (const auto *biography = GetObject(j, "biography"sv)) {
		auto text = GetString(*biography, "content"sv);
		if (text.empty())
			text = GetString(*biography, "summary"sv);

		if (!text.empty()) {
			Add(info, "language"sv,
			    GetString(*biography, "language"sv));
			Add(info, "source"sv, GetString(*biography, "source"sv));
			AddText(info, "biography"sv, text);
		}
	}

	if (const auto *list = similar.is_object()
	    ? GetObject(similar, "artists"sv)
	    : nullptr) {
		std::size_t n = 0;

		if (const auto *items = GetArray(*list, "items"sv)) {
			for (const auto &i : *items) {
				if (!i.is_object())
					continue;

				const auto name = Strip(GetName(i));
				const auto id = GetId(i);
				if (name.empty() || id.empty())
					continue;

				if (n++ >= MAX_SIMILAR_ARTISTS)
					break;

				Add(info, "similar"sv, name);
				Add(info, "QOBUZ_ARTISTID"sv, id);
			}
		}
	}

	return info;
}

QobuzInfo
ParseQobuzTrackInfo(const nlohmann::json &j)
{
	QobuzInfo info;

	Add(info, "title"sv, GetTitle(j));
	AddName(info, "artist"sv, j, "performer"sv);
	AddName(info, "composer"sv, j, "composer"sv);
	Add(info, "work"sv, GetString(j, "work"sv));

	if (const auto *album = GetObject(j, "album"sv))
		Add(info, "QOBUZ_ALBUMID"sv, GetId(*album));

	AddAudio(info, j);
	Add(info, "isrc"sv, GetString(j, "isrc"sv));
	Add(info, "copyright"sv, GetString(j, "copyright"sv));
	AddPerformers(info, GetString(j, "performers"sv));

	return info;
}
