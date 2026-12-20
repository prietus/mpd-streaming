// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#include "Info.hxx"
#include "util/CharUtil.hxx"
#include "util/HtmlToText.hxx"
#include "util/StringStrip.hxx"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>

using std::string_view_literals::operator""sv;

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

[[gnu::pure]]
static std::string_view
GetString(const nlohmann::json &j, std::string_view name) noexcept
{
	if (!j.is_object())
		return {};

	const auto i = j.find(name);
	return i != j.end() && i->is_string()
		? std::string_view{i->get_ref<const std::string &>()}
		: std::string_view{};
}

[[gnu::pure]]
static unsigned
GetUnsigned(const nlohmann::json &j, std::string_view name) noexcept
{
	const auto i = j.find(name);
	return i != j.end() && i->is_number_unsigned()
		? i->get<unsigned>()
		: 0;
}

[[gnu::pure]]
static const nlohmann::json *
GetObject(const nlohmann::json &j, std::string_view name) noexcept
{
	if (!j.is_object())
		return nullptr;

	const auto i = j.find(name);
	return i != j.end() && i->is_object()
		? &*i
		: nullptr;
}

[[gnu::pure]]
static const nlohmann::json::array_t *
GetArray(const nlohmann::json &j, std::string_view name) noexcept
{
	if (!j.is_object())
		return nullptr;

	const auto i = j.find(name);
	return i != j.end() && i->is_array()
		? &i->get_ref<const nlohmann::json::array_t &>()
		: nullptr;
}

/**
 * @return the id or an empty string if there is none
 */
static std::string
GetId(const nlohmann::json &j)
{
	const auto i = j.find("id"sv);
	return i != j.end() && i->is_number_unsigned()
		? fmt::format("{}"sv, i->get<std::uint_least64_t>())
		: std::string{};
}

/**
 * Add a value unless it is empty.  Characters which would break the
 * protocol are replaced.
 */
static void
Add(TidalInfo &info, std::string_view name, std::string_view value)
{
	std::string s{value};
	std::replace_if(s.begin(), s.end(), IsControlChar, ' ');

	const auto stripped = Strip(std::string_view{s});
	if (!stripped.empty())
		info.emplace_back(name, stripped);
}

static void
AddNumber(TidalInfo &info, std::string_view name, unsigned value)
{
	if (value > 0)
		info.emplace_back(name, fmt::format("{}"sv, value));
}

/**
 * The title of an album or a track, with its version
 * (e.g. "Remastered") if there is one.
 */
static std::string
GetTitle(const nlohmann::json &j)
{
	std::string title{GetString(j, "title"sv)};

	if (const auto version = GetString(j, "version"sv);
	    !version.empty() && title.find(version) == title.npos)
		title = fmt::format("{} ({})"sv, title, version);

	return title;
}

/**
 * Add the best quality in which Tidal has this album or track:
 * "HI_RES_LOSSLESS", "LOSSLESS", "HIGH" or "LOW".
 */
static void
AddQuality(TidalInfo &info, const nlohmann::json &j)
{
	/* "audioQuality" does not tell this one for all items */
	if (const auto *metadata = GetObject(j, "mediaMetadata"sv))
		if (const auto *tags = GetArray(*metadata, "tags"sv))
			if (std::find(tags->begin(), tags->end(),
				      "HIRES_LOSSLESS"sv) != tags->end()) {
				Add(info, "quality"sv, "HI_RES_LOSSLESS"sv);
				return;
			}

	Add(info, "quality"sv, GetString(j, "audioQuality"sv));
}

static void
AddArtist(TidalInfo &info, std::string_view name, const nlohmann::json &j)
{
	const auto artist = Strip(GetString(j, "name"sv));
	if (artist.empty())
		return;

	Add(info, name, artist);
	Add(info, "TIDAL_ARTISTID"sv, GetId(j));
}

/**
 * Add the main artists of an album with their ids.
 */
static void
AddAlbumArtists(TidalInfo &info, const nlohmann::json &j)
{
	const std::size_t old_size = info.size();

	if (const auto *artists = GetArray(j, "artists"sv))
		for (const auto &i : *artists)
			if (GetString(i, "type"sv) == "MAIN"sv)
				AddArtist(info, "artist"sv, i);

	if (info.size() == old_size)
		if (const auto *artist = GetObject(j, "artist"sv))
			AddArtist(info, "artist"sv, *artist);
}

std::string
StripTidalLinks(std::string_view text)
{
	static constexpr auto open = "[wimpLink"sv;
	static constexpr auto close = "[/wimpLink]"sv;

	std::string result;
	result.reserve(text.size());

	while (!text.empty()) {
		const auto i = text.find('[');
		result.append(text.substr(0, i));
		if (i == text.npos)
			break;

		text.remove_prefix(i);

		if (text.starts_with(close)) {
			text.remove_prefix(close.size());
		} else if (const auto end = text.find(']');
			   text.starts_with(open) && end != text.npos &&
			   (end == open.size() || text[open.size()] == ' ')) {
			text.remove_prefix(end + 1);
		} else {
			/* an ordinary bracket */
			result.push_back('[');
			text.remove_prefix(1);
		}
	}

	return result;
}

/**
 * Add a review or a biography.
 *
 * @param j the response which contains "text" and "source"
 */
static void
AddText(TidalInfo &info, std::string_view name, const nlohmann::json &j)
{
	auto text = GetString(j, "text"sv);
	if (text.empty())
		text = GetString(j, "summary"sv);

	const auto paragraphs = HtmlToText(StripTidalLinks(text));
	if (paragraphs.empty())
		return;

	Add(info, "source"sv, GetString(j, "source"sv));
	for (const auto &i : paragraphs)
		Add(info, name, i);
}

/**
 * Add the people who have made a track.  Tidal sends the roles with
 * their people; this sends the people with their roles.
 */
static void
AddCredits(TidalInfo &info, const nlohmann::json &credits)
{
	if (!credits.is_array())
		return;

	struct Person {
		std::string_view name;
		std::vector<std::string_view> roles;
	};

	std::vector<Person> people;

	for (const auto &credit : credits) {
		const auto role = Strip(GetString(credit, "type"sv));
		const auto *contributors = GetArray(credit, "contributors"sv);
		if (role.empty() || contributors == nullptr)
			continue;

		for (const auto &i : *contributors) {
			const auto name = Strip(GetString(i, "name"sv));
			if (name.empty())
				continue;

			auto p = std::find_if(people.begin(), people.end(),
					      [name](const auto &person){
						      return person.name == name;
					      });
			if (p == people.end())
				p = people.emplace(p, Person{name, {}});

			if (std::find(p->roles.begin(), p->roles.end(),
				      role) == p->roles.end())
				p->roles.push_back(role);
		}
	}

	for (const auto &person : people) {
		Add(info, "performer"sv, person.name);
		for (const auto role : person.roles)
			Add(info, "role"sv, role);
	}
}

/**
 * Image ids are inserted into URLs, therefore be strict.
 */
[[gnu::pure]]
static bool
IsValidImageId(std::string_view id) noexcept
{
	return !id.empty() && std::all_of(id.begin(), id.end(), [](char ch){
		return IsAlphaNumericASCII(ch) || ch == '-';
	});
}

TidalInfo
ParseTidalAlbumInfo(const nlohmann::json &j, const nlohmann::json &review)
{
	TidalInfo info;

	Add(info, "title"sv, GetTitle(j));
	AddAlbumArtists(info, j);
	Add(info, "date"sv, GetString(j, "releaseDate"sv));

	std::string type{GetString(j, "type"sv)};
	std::transform(type.begin(), type.end(), type.begin(), ToLowerASCII);
	Add(info, "type"sv, type);

	AddNumber(info, "tracks"sv, GetUnsigned(j, "numberOfTracks"sv));
	AddNumber(info, "discs"sv, GetUnsigned(j, "numberOfVolumes"sv));
	AddNumber(info, "duration"sv, GetUnsigned(j, "duration"sv));
	AddQuality(info, j);
	Add(info, "upc"sv, GetString(j, "upc"sv));
	Add(info, "copyright"sv, GetString(j, "copyright"sv));
	AddText(info, "description"sv, review);

	return info;
}

TidalInfo
ParseTidalArtistInfo(const nlohmann::json &j, const nlohmann::json &bio,
		     const nlohmann::json &similar)
{
	TidalInfo info;

	Add(info, "name"sv, GetString(j, "name"sv));

	if (const auto picture = GetString(j, "picture"sv);
	    IsValidImageId(picture)) {
		std::string path{picture};
		std::replace(path.begin(), path.end(), '-', '/');
		Add(info, "image"sv,
		    fmt::format("https://resources.tidal.com/images/{}/750x750.jpg"sv,
				path));
	}

	AddText(info, "biography"sv, bio);

	if (const auto *items = GetArray(similar, "items"sv)) {
		std::size_t n = 0;

		for (const auto &i : *items) {
			if (!i.is_object() || GetId(i).empty() ||
			    Strip(GetString(i, "name"sv)).empty())
				continue;

			if (n++ >= MAX_SIMILAR_ARTISTS)
				break;

			AddArtist(info, "similar"sv, i);
		}
	}

	return info;
}

TidalInfo
ParseTidalTrackInfo(const nlohmann::json &j, const nlohmann::json &credits)
{
	TidalInfo info;

	Add(info, "title"sv, GetTitle(j));

	if (const auto *artist = GetObject(j, "artist"sv))
		Add(info, "artist"sv, GetString(*artist, "name"sv));

	if (const auto *album = GetObject(j, "album"sv))
		Add(info, "TIDAL_ALBUMID"sv, GetId(*album));

	AddQuality(info, j);
	Add(info, "isrc"sv, GetString(j, "isrc"sv));
	Add(info, "copyright"sv, GetString(j, "copyright"sv));
	AddNumber(info, "bpm"sv, GetUnsigned(j, "bpm"sv));

	if (const auto key = GetString(j, "key"sv); !key.empty()) {
		std::string scale{GetString(j, "keyScale"sv)};
		std::transform(scale.begin(), scale.end(), scale.begin(),
			       ToLowerASCII);
		Add(info, "key"sv, fmt::format("{} {}"sv, key, scale));
	}

	AddCredits(info, credits);

	return info;
}

/**
 * Add each line of a text.
 *
 * @param keep_empty keep the empty lines between others (they
 * separate the stanzas)?
 */
static void
AddLines(TidalInfo &info, std::string_view name, std::string_view text,
	 bool keep_empty)
{
	const std::size_t old_size = info.size();

	while (!text.empty()) {
		const auto end = text.find('\n');

		std::string line{text.substr(0, end)};
		std::replace_if(line.begin(), line.end(), IsControlChar, ' ');
		const auto stripped = Strip(std::string_view{line});

		if (!stripped.empty() ||
		    (keep_empty && info.size() > old_size))
			info.emplace_back(name, stripped);

		text = end == text.npos
			? std::string_view{}
			: text.substr(end + 1);
	}

	while (info.size() > old_size && info.back().second.empty())
		info.pop_back();
}

TidalInfo
ParseTidalLyrics(const nlohmann::json &j)
{
	TidalInfo info;

	Add(info, "provider"sv, GetString(j, "lyricsProvider"sv));
	AddLines(info, "synced"sv, GetString(j, "subtitles"sv), false);
	AddLines(info, "text"sv, GetString(j, "lyrics"sv), true);

	if (info.size() == 1)
		/* just the provider is nothing */
		info.clear();

	return info;
}
