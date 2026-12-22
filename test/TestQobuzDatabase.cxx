// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#include "db/plugins/qobuz/Catalog.hxx"
#include "db/plugins/qobuz/Fetch.hxx"
#include "db/plugins/qobuz/Info.hxx"
#include "db/plugins/qobuz/Names.hxx"
#include "db/plugins/qobuz/Playlists.hxx"
#include "db/plugins/qobuz/PlaylistWrite.hxx"
#include "db/plugins/qobuz/Query.hxx"
#include "input/plugins/QobuzJson.hxx"
#include "lib/icu/Init.hxx"
#include "song/Filter.hxx"
#include "song/LightSong.hxx"
#include "song/StringFilter.hxx"
#include "tag/Builder.hxx"
#include "tag/Tag.hxx"

#include <fmt/format.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <random>

using std::string_view_literals::operator""sv;

static SongFilter
ParseFilter(std::initializer_list<const char *> args, bool fold_case=false)
{
	SongFilter filter;
	filter.Parse(std::span{args.begin(), args.size()}, fold_case);
	filter.Optimize();
	return filter;
}

[[gnu::pure]]
static std::string_view
GetTagValue(const Tag &tag, TagType type) noexcept
{
	const char *value = tag.GetValue(type);
	return value != nullptr ? std::string_view{value} : std::string_view{};
}

class QobuzDatabase : public ::testing::Test {
protected:
	void SetUp() override {
		IcuInit();
	}

	void TearDown() override {
		IcuFinish();
	}
};

TEST_F(QobuzDatabase, PathSegment)
{
	EXPECT_EQ(MakeQobuzPathSegment("Kind Of Blue"sv), "Kind Of Blue");
	EXPECT_EQ(MakeQobuzPathSegment("AC/DC"sv), "AC\xe2\x88\x95" "DC");
	EXPECT_EQ(MakeQobuzPathSegment(" a\nb\t"sv), "a b");
	EXPECT_EQ(MakeQobuzPathSegment(""sv), "_");
	EXPECT_EQ(MakeQobuzPathSegment(".."sv), "_..");
}

TEST_F(QobuzDatabase, Names)
{
	const std::array albums{
		QobuzAlbum{"a1", "X", {"9", "A/B"}, "1976-12-08", false},
		QobuzAlbum{"a2", "X", {"9", "A/B"}, "1976-12-08", false},
		QobuzAlbum{"a3", "X", {"9", "A/B"}, "1976-12-08", true},
		QobuzAlbum{"a4", "Y", {"9", "A/B"}, "", false},
	};

	EXPECT_EQ(MakeQobuzNames(albums, true),
		  (std::vector<std::string>{
			  "A\xe2\x88\x95" "B - X (1976) [a1]",
			  "A\xe2\x88\x95" "B - X (1976) [a2]",
			  "A\xe2\x88\x95" "B - X (1976) [Hi-Res]",
			  "A\xe2\x88\x95" "B - Y",
		  }));

	EXPECT_EQ(MakeQobuzNames(albums, false),
		  (std::vector<std::string>{
			  "1976 - X [a1]", "1976 - X [a2]",
			  "1976 - X [Hi-Res]", "Y",
		  }));

	const std::array playlists{
		QobuzPlaylist{"1", "Jazz"},
		QobuzPlaylist{"2", "Jazz"},
		QobuzPlaylist{"3", ""},
	};

	EXPECT_EQ(MakeQobuzNames(playlists),
		  (std::vector<std::string>{"Jazz [1]", "Jazz [2]", "_"}));
}

TEST_F(QobuzDatabase, Ids)
{
	EXPECT_TRUE(IsQobuzId("13176083"sv));
	EXPECT_TRUE(IsQobuzId("y5ze2lnjhm3ze"sv));
	EXPECT_FALSE(IsQobuzId(""sv));
	EXPECT_FALSE(IsQobuzId("1&x=2"sv));
	EXPECT_FALSE(IsQobuzId("1/2"sv));
	EXPECT_FALSE(IsQobuzId("a b"sv));
	EXPECT_FALSE(IsQobuzId(std::string(41, '1')));

	EXPECT_EQ(ParseQobuzTrackUri("qobuz://track/123"sv), "123"sv);
	EXPECT_EQ(ParseQobuzTrackUri("qobuz://track/"sv), ""sv);
	EXPECT_EQ(ParseQobuzTrackUri("qobuz://track/12/../3"sv), ""sv);
	EXPECT_EQ(ParseQobuzTrackUri("qobuz://track/12?a=b"sv), ""sv);
	EXPECT_EQ(ParseQobuzTrackUri("qobuz://album/123"sv), ""sv);
	EXPECT_EQ(ParseQobuzTrackUri("tidal://track/123"sv), ""sv);
	EXPECT_EQ(ParseQobuzTrackUri("Albums/foo"sv), ""sv);
}

TEST_F(QobuzDatabase, ImageUrl)
{
	EXPECT_TRUE(IsQobuzImageUrl("https://static.qobuz.com/images/covers/ze/m3/y5ze2lnjhm3ze_600.jpg"sv));

	/* credentials must never be sent to anything else */
	EXPECT_FALSE(IsQobuzImageUrl("http://static.qobuz.com/images/covers/a_600.jpg"sv));
	EXPECT_FALSE(IsQobuzImageUrl("https://static.qobuz.com.example.com/images/a.jpg"sv));
	EXPECT_FALSE(IsQobuzImageUrl("https://example.com/images/a.jpg"sv));
	EXPECT_FALSE(IsQobuzImageUrl("https://static.qobuz.com/images/a.jpg?b=c"sv));
	EXPECT_FALSE(IsQobuzImageUrl("album/get?album_id=1"sv));
}

TEST_F(QobuzDatabase, Query)
{
	{
		const auto f = ParseFilter({"artist", "Miles Davis", "album", "Kind Of Blue"});
		const QobuzQuery q{f};
		ASSERT_NE(q.artist, nullptr);
		EXPECT_EQ(q.artist->GetValue(), "Miles Davis");
		ASSERT_NE(q.album, nullptr);
		EXPECT_EQ(q.album->GetValue(), "Kind Of Blue");
		EXPECT_FALSE(q.has_title);
		EXPECT_EQ(q.text, "Miles Davis Kind Of Blue");
	}

	{
		/* a substring is not an exact artist name */
		const auto f = ParseFilter({"artist", "mile"}, true);
		const QobuzQuery q{f};
		EXPECT_EQ(q.artist, nullptr);
		EXPECT_EQ(q.text, "mile");
	}

	{
		const auto f = ParseFilter({"((artist == \"A\") AND (albumartist == \"A\") AND (title != \"B\") AND (genre == \"C\"))"});
		const QobuzQuery q{f};
		EXPECT_NE(q.artist, nullptr);
		EXPECT_FALSE(q.has_title);
		EXPECT_EQ(q.text, "A");
	}

	{
		const auto f = ParseFilter({"any", "so what"}, true);
		const QobuzQuery q{f};
		EXPECT_TRUE(q.has_title);
		EXPECT_EQ(q.text, "so what");
	}

	{
		const auto f = ParseFilter({"file", "qobuz://track/123"});
		EXPECT_EQ(QobuzQuery{f}.track_id, "123"sv);
	}

	{
		const auto f = ParseFilter({"genre", "Jazz"});
		EXPECT_TRUE(QobuzQuery{f}.text.empty());
	}
}

TEST_F(QobuzDatabase, IdQuery)
{
	{
		const auto f = ParseFilter({"((QOBUZ_ALBUMID == \"y5ze2lnjhm3ze\") AND (title contains \"B\"))"});
		const QobuzQuery q{f};
		EXPECT_EQ(q.album_id, "y5ze2lnjhm3ze"sv);
		EXPECT_TRUE(q.artist_id.empty());
		EXPECT_FALSE(q.impossible);
		/* the id is not a text to search for */
		EXPECT_EQ(q.text, "B");
	}

	{
		const auto f = ParseFilter({"qobuz_artistid", "45", "album", "X"});
		const QobuzQuery q{f};
		EXPECT_EQ(q.artist_id, "45"sv);
		EXPECT_TRUE(q.album_id.empty());
		ASSERT_NE(q.album, nullptr);
		EXPECT_FALSE(q.has_title);
	}

	{
		/* only a complete id can be looked up */
		const auto f = ParseFilter({"qobuz_albumid", "12"}, true);
		const QobuzQuery q{f};
		EXPECT_TRUE(q.album_id.empty());
		EXPECT_FALSE(q.impossible);
		EXPECT_TRUE(q.text.empty());
	}

	{
		/* songs without an id are not from Qobuz */
		const auto f = ParseFilter({"((QOBUZ_ALBUMID == \"\") AND (album == \"X\"))"});
		EXPECT_TRUE(QobuzQuery{f}.impossible);
	}

	{
		const auto f = ParseFilter({"(QOBUZ_ALBUMID != \"\")"});
		const QobuzQuery q{f};
		EXPECT_FALSE(q.impossible);
		EXPECT_TRUE(q.album_id.empty());
	}

	{
		/* this can not be a part of a request to Qobuz */
		const auto f = ParseFilter({"qobuz_albumid", "../x"});
		EXPECT_TRUE(QobuzQuery{f}.impossible);
	}

	/* songs with an id of Tidal are not from Qobuz, but those
	   without one may be */
	{
		const auto f = ParseFilter({"((TIDAL_ALBUMID == \"123\") AND (album == \"X\"))"});
		EXPECT_TRUE(QobuzQuery{f}.impossible);
	}

	{
		const auto f = ParseFilter({"(TIDAL_ARTISTID != \"\")"});
		EXPECT_TRUE(QobuzQuery{f}.impossible);
	}

	{
		const auto f = ParseFilter({"((TIDAL_ALBUMID == \"\") AND (album == \"X\"))"});
		const QobuzQuery q{f};
		EXPECT_FALSE(q.impossible);
		EXPECT_EQ(q.text, "X");
	}

	{
		const auto f = ParseFilter({"(TIDAL_ALBUMID != \"123\")"});
		EXPECT_FALSE(QobuzQuery{f}.impossible);
	}

	{
		TagBuilder b;
		b.AddItem(TAG_TITLE, "T");
		b.AddItemUnchecked(TAG_QOBUZ_ALBUMID, "a1b2");
		b.AddItemUnchecked(TAG_QOBUZ_ARTISTID, "7");
		const auto tag = b.Commit();
		const LightSong song{"qobuz://track/1", tag};

		const auto match = [&song](std::initializer_list<const char *> args,
					   bool fold_case=false){
			const auto f = ParseFilter(args, fold_case);
			return MatchQobuzSong(&f, song);
		};

		EXPECT_TRUE(match({"qobuz_albumid", "a1b2"}));
		EXPECT_FALSE(match({"qobuz_albumid", "a1"}));
		EXPECT_TRUE(match({"qobuz_artistid", "7"}));
		EXPECT_FALSE(match({"qobuz_artistid", "9"}));
		EXPECT_FALSE(match({"(QOBUZ_ALBUMID == \"\")"}));
		EXPECT_TRUE(match({"(QOBUZ_ALBUMID != \"\")"}));
		EXPECT_TRUE(match({"(TIDAL_ALBUMID == \"\")"}));

		/* the ids are not words of the song ("search any") */
		EXPECT_FALSE(match({"any", "a1b2"}, true));
		EXPECT_FALSE(match({"any", "t 7"}, true));
		EXPECT_TRUE(match({"any", "t"}, true));
	}
}

TEST_F(QobuzDatabase, Match)
{
	TagBuilder b;
	b.AddItem(TAG_ARTIST, "Miles Davis");
	b.AddItem(TAG_TITLE, "So What");
	/* like the plugin does it: comments are disabled by default
	   in "metadata_to_use" */
	b.AddItemUnchecked(TAG_COMMENT, "QOBUZ HI-RES");
	const auto tag = b.Commit();
	const LightSong song{"qobuz://track/1", tag};

	EXPECT_TRUE(MatchQobuzSong(nullptr, song));

	const auto match = [&song](std::initializer_list<const char *> args, bool fold_case){
		const auto f = ParseFilter(args, fold_case);
		return MatchQobuzSong(&f, song);
	};

	EXPECT_TRUE(match({"any", "davis what"}, true));
	EXPECT_TRUE(match({"any", "  what "}, true));
	EXPECT_FALSE(match({"any", "davis why"}, true));

	/* the comment is not metadata from Qobuz */
	EXPECT_FALSE(match({"any", "qobuz"}, true));
	EXPECT_TRUE(match({"comment", "QOBUZ HI-RES"}, false));

	EXPECT_TRUE(match({"artist", "Miles Davis"}, false));
	EXPECT_FALSE(match({"artist", "miles davis"}, false));
	EXPECT_TRUE(match({"artist", "miles"}, true));
	EXPECT_FALSE(match({"artist", "Miles Davis", "title", "Blue in Green"}, false));

	EXPECT_TRUE(match({"base", "Albums/Foo", "artist", "Miles Davis"}, false));
	EXPECT_FALSE(match({"base", "Albums/Foo", "artist", "Other"}, false));
}

TEST_F(QobuzDatabase, TrackTag)
{
	/* a track as "track/get" and searches send it */
	const auto track = nlohmann::json::parse(R"({
		"id": 13176083, "title": "So What", "version": null,
		"duration": 547, "track_number": 1, "media_number": 2,
		"work": null, "hires_streamable": true, "streamable": true,
		"performer": {"id": 6760, "name": "Miles Davis"},
		"composer": {"id": 6760, "name": "Miles Davis"},
		"album": {
			"id": "5099749522428", "title": "Kind Of Blue",
			"version": "Legacy Edition",
			"release_date_original": "1959-08-17",
			"artist": {"id": 6760, "name": "Miles Davis Sextet"},
			"genre": {"name": "Jazz"},
			"label": {"name": "Columbia"}
		}
	})");

	{
		const auto tag = QobuzJson::MakeTrackTag(track);
		EXPECT_EQ(GetTagValue(tag, TAG_TITLE), "So What"sv);
		EXPECT_EQ(GetTagValue(tag, TAG_ARTIST), "Miles Davis"sv);
		EXPECT_EQ(GetTagValue(tag, TAG_ALBUM_ARTIST), "Miles Davis Sextet"sv);
		EXPECT_EQ(GetTagValue(tag, TAG_ALBUM), "Kind Of Blue (Legacy Edition)"sv);
		EXPECT_EQ(GetTagValue(tag, TAG_DATE), "1959-08-17"sv);
		EXPECT_EQ(GetTagValue(tag, TAG_GENRE), "Jazz"sv);
		EXPECT_EQ(GetTagValue(tag, TAG_LABEL), "Columbia"sv);
		EXPECT_EQ(GetTagValue(tag, TAG_COMPOSER), "Miles Davis"sv);
		EXPECT_EQ(GetTagValue(tag, TAG_TRACK), "1"sv);
		EXPECT_EQ(GetTagValue(tag, TAG_DISC), "2"sv);
		EXPECT_EQ(GetTagValue(tag, TAG_COMMENT), "QOBUZ HI-RES"sv);
		/* the ids of the album and of its main artist (not of
		   the performer), though these tags are disabled */
		EXPECT_EQ(GetTagValue(tag, TAG_QOBUZ_ALBUMID), "5099749522428"sv);
		EXPECT_EQ(GetTagValue(tag, TAG_QOBUZ_ARTISTID), "6760"sv);
		EXPECT_EQ(GetTagValue(tag, TAG_WORK), ""sv);
		EXPECT_EQ(tag.duration, SignedSongTime::FromS(547));
	}

	/* a track inside "album/get" has no album; and this is how
	   the list of an artist's releases describes an album */
	const auto bare = nlohmann::json::parse(R"({
		"id": 1, "title": "Aria", "version": "Live",
		"work": "Goldberg Variations", "duration": 100,
		"hires_streamable": false
	})");
	const auto release = nlohmann::json::parse(R"({
		"id": "abc", "title": "Bach",
		"dates": {"original": "2001-02-03"},
		"rights": {"streamable": true, "hires_streamable": true},
		"artist": {"id": 2, "name": {"display": "Glenn Gould"}}
	})");

	{
		const auto tag = QobuzJson::MakeTrackTag(bare, &release);
		EXPECT_EQ(GetTagValue(tag, TAG_TITLE), "Aria (Live)"sv);
		EXPECT_EQ(GetTagValue(tag, TAG_WORK), "Goldberg Variations"sv);
		EXPECT_EQ(GetTagValue(tag, TAG_ARTIST), "Glenn Gould"sv);
		EXPECT_EQ(GetTagValue(tag, TAG_ALBUM_ARTIST), "Glenn Gould"sv);
		EXPECT_EQ(GetTagValue(tag, TAG_ALBUM), "Bach"sv);
		EXPECT_EQ(GetTagValue(tag, TAG_DATE), "2001-02-03"sv);
		EXPECT_EQ(GetTagValue(tag, TAG_COMMENT), "QOBUZ"sv);
		EXPECT_EQ(GetTagValue(tag, TAG_QOBUZ_ALBUMID), "abc"sv);
		EXPECT_EQ(GetTagValue(tag, TAG_QOBUZ_ARTISTID), "2"sv);
	}

	EXPECT_TRUE(QobuzJson::IsHires(release));
	EXPECT_TRUE(QobuzJson::IsStreamable(release));
	EXPECT_TRUE(QobuzJson::IsStreamable(bare));
	EXPECT_FALSE(QobuzJson::IsStreamable(nlohmann::json::parse(R"({"streamable": false})")));
	EXPECT_FALSE(QobuzJson::IsStreamable(nlohmann::json::parse(R"({"rights": {"streamable": false}})")));
	EXPECT_FALSE(QobuzJson::IsStreamable(nlohmann::json{}));

	EXPECT_EQ(QobuzJson::GetId(track), "13176083");
	EXPECT_EQ(QobuzJson::GetId(release), "abc");
	EXPECT_EQ(QobuzJson::GetId(nlohmann::json::parse(R"({"id": 1.5})")), "");
	EXPECT_EQ(QobuzJson::GetDate(nlohmann::json::parse(R"({"release_date_original": "soon"})")), ""sv);

	/* a tag without anything must not crash */
	const auto empty = QobuzJson::MakeTrackTag(nlohmann::json::parse("{}"));
	EXPECT_EQ(GetTagValue(empty, TAG_COMMENT), "QOBUZ"sv);
	EXPECT_EQ(GetTagValue(empty, TAG_QOBUZ_ALBUMID), ""sv);
}

[[gnu::pure]]
static std::string
ToString(const QobuzInfo &info)
{
	std::string result;
	for (const auto &[name, value] : info) {
		result += name;
		result += ": ";
		result += value;
		result += '\n';
	}

	return result;
}

TEST_F(QobuzDatabase, AlbumInfo)
{
	const auto album = nlohmann::json::parse(R"json({
		"id": "0886444350747",
		"title": "Kind of Blue (Mono)", "version": "Mono Version",
		"artist": {"id": 6760, "name": "Miles Davis"},
		"artists": [
			{"id": 6760, "name": "Miles Davis", "roles": ["main-artist"]},
			{"id": 7, "name": "Somebody", "roles": ["featured-artist"]}
		],
		"composer": {"id": 6760, "name": "Miles Davis"},
		"label": {"id": 10106072, "name": "Columbia/Legacy"},
		"genre": {"id": 80, "name": "Jazz"},
		"release_date_original": "1959-08-17",
		"release_type": "album",
		"tracks_count": 5, "media_count": 1, "duration": 2729,
		"maximum_bit_depth": 24, "maximum_sampling_rate": 96,
		"maximum_channel_count": 2,
		"upc": "0886444350747",
		"copyright": "Originally released 1959.\r\nAll rights reserved",
		"awards": [
			{"name": "Qobuzissime", "award_id": "88"},
			{"name": ""},
			"malformed"
		],
		"goodies": [
			{"name": "Livret", "url": "https://static.qobuz.com/goodies/06/000071160.pdf"},
			{"name": "Video", "url": "https://static.qobuz.com/goodies/06/1.mp4"},
			{"name": "Evil", "url": "javascript:alert(1).pdf"}
		],
		"description": "The <em>best</em> album.<br />\u00a9 Qobuz",
		"description_language": "en"
	})json");

	EXPECT_EQ(ToString(ParseQobuzAlbumInfo(album)),
		  "title: Kind of Blue (Mono) (Mono Version)\n"
		  "artist: Miles Davis\n"
		  "QOBUZ_ARTISTID: 6760\n"
		  "composer: Miles Davis\n"
		  "label: Columbia/Legacy\n"
		  "QOBUZ_LABELID: 10106072\n"
		  "genre: Jazz\n"
		  "date: 1959-08-17\n"
		  "type: album\n"
		  "tracks: 5\n"
		  "discs: 1\n"
		  "duration: 2729\n"
		  "audio: 96000:24:2\n"
		  "upc: 0886444350747\n"
		  "copyright: Originally released 1959.  All rights reserved\n"
		  "award: Qobuzissime\n"
		  "booklet: https://static.qobuz.com/goodies/06/000071160.pdf\n"
		  "language: en\n"
		  "description: The best album.\n"
		  "description: \xc2\xa9 Qobuz\n");

	/* two main artists, CD quality, nothing else */
	const auto classical = nlohmann::json::parse(R"json({
		"title": "9 Symphonies",
		"artist": {"id": 1, "name": "Various"},
		"artists": [
			{"id": 56836, "name": "Berliner Philharmoniker", "roles": ["main-artist", "orchestra"]},
			{"id": 24128, "name": "Herbert von Karajan", "roles": ["main-artist", "conductor"]}
		],
		"maximum_bit_depth": 16, "maximum_sampling_rate": 44.1,
		"maximum_channel_count": 2,
		"description": null, "description_language": "en",
		"awards": null, "goodies": []
	})json");

	EXPECT_EQ(ToString(ParseQobuzAlbumInfo(classical)),
		  "title: 9 Symphonies\n"
		  "artist: Berliner Philharmoniker\n"
		  "QOBUZ_ARTISTID: 56836\n"
		  "artist: Herbert von Karajan\n"
		  "QOBUZ_ARTISTID: 24128\n"
		  "audio: 44100:16:2\n");

	/* without the list of artists, there is the main one */
	EXPECT_EQ(ToString(ParseQobuzAlbumInfo(nlohmann::json::parse(R"json({
		"artist": {"id": 2, "name": {"display": "Glenn Gould"}}
	})json"))),
		  "artist: Glenn Gould\n"
		  "QOBUZ_ARTISTID: 2\n");

	EXPECT_TRUE(ParseQobuzAlbumInfo(nlohmann::json::parse("{}")).empty());
}

TEST_F(QobuzDatabase, ArtistInfo)
{
	const auto artist = nlohmann::json::parse(R"json({
		"id": 6760, "name": "Miles Davis", "albums_count": 5902,
		"image": {
			"small": "https://static.qobuz.com/images/artists/covers/small/33.jpg",
			"large": "https://static.qobuz.com/images/artists/covers/large/33.jpg"
		},
		"biography": {
			"summary": "Short.",
			"content": "A long career.\n<br />&copy  TiVo",
			"source": "Rovi", "language": "es"
		}
	})json");
	const auto similar = nlohmann::json::parse(R"json({
		"artists": {
			"total": 74,
			"items": [
				{"id": 35032, "name": "Sonny Rollins"},
				{"id": 1, "name": ""},
				{"name": "No id"},
				{"id": 44, "name": {"display": "John Coltrane"}}
			]
		}
	})json");

	EXPECT_EQ(ToString(ParseQobuzArtistInfo(artist, similar)),
		  "name: Miles Davis\n"
		  "albums: 5902\n"
		  "image: https://static.qobuz.com/images/artists/covers/large/33.jpg\n"
		  "language: es\n"
		  "source: Rovi\n"
		  "biography: A long career.\n"
		  "biography: \xc2\xa9 TiVo\n"
		  "similar: Sonny Rollins\n"
		  "QOBUZ_ARTISTID: 35032\n"
		  "similar: John Coltrane\n"
		  "QOBUZ_ARTISTID: 44\n");

	/* no biography, and the other request has failed */
	EXPECT_EQ(ToString(ParseQobuzArtistInfo(nlohmann::json::parse(R"json({
		"name": {"display": "Nobody"}, "image": null,
		"biography": {"summary": "Short.", "content": null, "language": "en"}
	})json"), nlohmann::json{})),
		  "name: Nobody\n"
		  "language: en\n"
		  "biography: Short.\n");

	EXPECT_EQ(ToString(ParseQobuzArtistInfo(nlohmann::json::parse(R"json({
		"name": "Nobody", "biography": null
	})json"), nlohmann::json::parse(R"json({"artists": {"items": null}})json"))),
		  "name: Nobody\n");
}

TEST_F(QobuzDatabase, TrackInfo)
{
	const auto track = nlohmann::json::parse(R"json({
		"id": 20273753, "title": "So What", "version": "Mono Version",
		"performer": {"id": 6760, "name": "Miles Davis"},
		"composer": {"id": 6760, "name": "Miles Davis"},
		"work": null,
		"isrc": "USSM11304993",
		"copyright": "Originally released 1959",
		"maximum_bit_depth": 24, "maximum_sampling_rate": 88.2,
		"maximum_channel_count": 2,
		"album": {"id": "0886444350747", "title": "Kind of Blue"},
		"performers": "Miles Davis, Composer, Main Artist, Trumpet\r - Jimmy Cobb, Drums\r - Julian \"Cannonball\" Adderley, Alto Saxophone - Berliner Philharmoniker - , Producer -  - Engineer  - (Tonmeister)"
	})json");

	EXPECT_EQ(ToString(ParseQobuzTrackInfo(track)),
		  "title: So What (Mono Version)\n"
		  "artist: Miles Davis\n"
		  "composer: Miles Davis\n"
		  "QOBUZ_ALBUMID: 0886444350747\n"
		  "audio: 88200:24:2\n"
		  "isrc: USSM11304993\n"
		  "copyright: Originally released 1959\n"
		  "performer: Miles Davis\n"
		  "role: Composer\n"
		  "role: Main Artist\n"
		  "role: Trumpet\n"
		  "performer: Jimmy Cobb\n"
		  "role: Drums\n"
		  "performer: Julian \"Cannonball\" Adderley\n"
		  "role: Alto Saxophone\n"
		  "performer: Berliner Philharmoniker\n"
		  "performer: Engineer\n"
		  "performer: (Tonmeister)\n");

	EXPECT_TRUE(ParseQobuzTrackInfo(nlohmann::json::parse("{}")).empty());
}

TEST_F(QobuzDatabase, PlaylistNames)
{
	EXPECT_TRUE(IsQobuzPlaylistName("Qobuz Favorites"sv));
	EXPECT_TRUE(IsQobuzPlaylistName("Qobuz: Jazz"sv));
	EXPECT_TRUE(IsQobuzPlaylistName("Qobuz:  "sv));

	EXPECT_FALSE(IsQobuzPlaylistName(""sv));
	EXPECT_FALSE(IsQobuzPlaylistName("Qobuz: "sv));
	EXPECT_FALSE(IsQobuzPlaylistName("Qobuz"sv));
	EXPECT_FALSE(IsQobuzPlaylistName("Qobuz favorites"sv));
	EXPECT_FALSE(IsQobuzPlaylistName("qobuz: Jazz"sv));
	EXPECT_FALSE(IsQobuzPlaylistName("Tidal: Jazz"sv));
	EXPECT_FALSE(IsQobuzPlaylistName("Tidal Favorites"sv));
	EXPECT_FALSE(IsQobuzPlaylistName("Jazz"sv));
}

TEST_F(QobuzDatabase, Favorites)
{
	EXPECT_EQ(ParseQobuzFavoriteType("album"sv), QobuzFavoriteType::ALBUM);
	EXPECT_EQ(ParseQobuzFavoriteType("artist"sv), QobuzFavoriteType::ARTIST);
	EXPECT_EQ(ParseQobuzFavoriteType("track"sv), QobuzFavoriteType::TRACK);
	EXPECT_FALSE(ParseQobuzFavoriteType("mix"sv));
	EXPECT_FALSE(ParseQobuzFavoriteType("Album"sv));
	EXPECT_FALSE(ParseQobuzFavoriteType(""sv));

	const std::array<std::string, 1> one{"5099749522428"};
	const std::array<std::string, 2> two{"13176083", "13176084"};

	EXPECT_EQ(MakeQobuzFavoriteRequest(QobuzFavoriteType::ALBUM, one, true),
		  "favorite/create?album_ids=5099749522428");
	EXPECT_EQ(MakeQobuzFavoriteRequest(QobuzFavoriteType::ARTIST, one, false),
		  "favorite/delete?artist_ids=5099749522428");
	EXPECT_EQ(MakeQobuzFavoriteRequest(QobuzFavoriteType::TRACK, two, true),
		  "favorite/create?track_ids=13176083,13176084");
	EXPECT_EQ(MakeQobuzFavoriteRequest(QobuzFavoriteType::TRACK, two, false),
		  "favorite/delete?track_ids=13176083,13176084");
}

TEST_F(QobuzDatabase, ParsePlaylists)
{
	/* "playlist/getUserPlaylists" */
	const auto response = nlohmann::json::parse(R"({
		"user": {"id": 1234, "login": "somebody"},
		"playlists": {"offset": 0, "limit": 500, "total": 3, "items": [
			{"id": 76338861, "name": "Mine", "owner": {"id": 1234, "name": "somebody"}, "tracks_count": 7},
			{"id": 5551, "name": "An Introduction", "owner": {"id": 9, "name": "Qobuz"}},
			{"name": "no id"}
		]}
	})");

	const auto playlists = ParseQobuzPlaylists(response);
	ASSERT_EQ(playlists.size(), 2U);
	EXPECT_EQ(playlists[0].id, "76338861");
	EXPECT_EQ(playlists[0].title, "Mine");
	EXPECT_EQ(playlists[1].id, "5551");
	EXPECT_EQ(playlists[1].title, "An Introduction");

	EXPECT_ANY_THROW(ParseQobuzPlaylists(nlohmann::json::parse(R"({"status": "error"})")));

	EXPECT_TRUE(MakeQobuzPlaylistsRequest().starts_with("playlist/getUserPlaylists?"sv));
}

TEST_F(QobuzDatabase, ParsePlaylistEntries)
{
	/* "playlist/get" with "extra=tracks"; the same track twice,
	   and one which is not available */
	const auto response = nlohmann::json::parse(R"({
		"id": 76338861, "name": "Mine", "tracks_count": 3,
		"tracks": {"offset": 0, "limit": 500, "total": 3, "items": [
			{"id": 13176083, "playlist_track_id": 9001, "position": 1,
			 "title": "So What", "duration": 547, "streamable": true,
			 "performer": {"id": 6760, "name": "Miles Davis"},
			 "album": {"id": "5099749522428", "title": "Kind Of Blue",
				   "artist": {"id": 6760, "name": "Miles Davis"}}},
			{"id": 111, "playlist_track_id": 9002, "position": 2,
			 "title": "Gone", "duration": 1, "streamable": false,
			 "performer": {"id": 6760, "name": "Miles Davis"},
			 "album": {"id": "5099749522428", "title": "Kind Of Blue",
				   "artist": {"id": 6760, "name": "Miles Davis"}}},
			{"id": 13176083, "playlist_track_id": "9003", "position": 3,
			 "title": "So What", "duration": 547, "streamable": true,
			 "performer": {"id": 6760, "name": "Miles Davis"},
			 "album": {"id": "5099749522428", "title": "Kind Of Blue",
				   "artist": {"id": 6760, "name": "Miles Davis"}}}
		]}
	})");

	const auto entries = ParseQobuzPlaylistEntries(response);
	ASSERT_EQ(entries.size(), 3U);
	EXPECT_EQ(entries[0].id, "9001");
	EXPECT_EQ(entries[0].track_id, "13176083");
	EXPECT_TRUE(entries[0].visible);
	EXPECT_EQ(entries[1].id, "9002");
	EXPECT_EQ(entries[1].track_id, "111");
	EXPECT_FALSE(entries[1].visible);
	EXPECT_EQ(entries[2].id, "9003");
	EXPECT_EQ(entries[2].track_id, "13176083");
	EXPECT_TRUE(entries[2].visible);

	/* an entry which can not be referred to: nothing may be
	   modified then, because all positions would be wrong */
	EXPECT_ANY_THROW(ParseQobuzPlaylistEntries(nlohmann::json::parse(R"({
		"tracks": {"items": [{"id": 13176083, "streamable": true}]}
	})")));

	/* an empty playlist */
	EXPECT_TRUE(ParseQobuzPlaylistEntries(nlohmann::json::parse(R"({
		"tracks": {"offset": 0, "limit": 500, "total": 0, "items": []}
	})")).empty());
}

namespace {

/**
 * A playlist as Qobuz keeps it, and the requests which modify it; what
 * these do was observed with the real service.
 */
struct FakeQobuzPlaylist {
	struct Entry {
		std::string id, track_id;
	};

	std::vector<Entry> entries;

	unsigned next_id = 9000;

	[[gnu::pure]]
	static std::string_view GetParameter(std::string_view request,
					     std::string_view name) noexcept {
		const std::string key = fmt::format("{}=", name);
		for (auto i = request.find('?'); i != request.npos;
		     i = request.find('&', i + 1)) {
			auto rest = request.substr(i + 1);
			if (rest.starts_with(key)) {
				rest.remove_prefix(key.size());
				return rest.substr(0, rest.find('&'));
			}
		}

		ADD_FAILURE() << "no " << name << " in " << request;
		return {};
	}

	[[gnu::pure]]
	static std::vector<std::string> Split(std::string_view s) noexcept {
		std::vector<std::string> result;
		while (!s.empty()) {
			const auto comma = s.find(',');
			result.emplace_back(s.substr(0, comma));
			s = comma == s.npos ? std::string_view{} : s.substr(comma + 1);
		}

		return result;
	}

	/**
	 * "playlist/addTracks": at the end.
	 *
	 * @return the ids of the new entries
	 */
	std::vector<std::string> Add(std::span<const std::string> track_ids) {
		std::vector<std::string> result;
		for (const auto &i : track_ids) {
			entries.push_back({std::to_string(next_id++), i});
			result.push_back(entries.back().id);
		}

		return result;
	}

	void Handle(std::string_view request) {
		EXPECT_EQ(GetParameter(request, "playlist_id"sv), "42"sv);

		const auto ids = Split(GetParameter(request, "playlist_track_ids"sv));
		EXPECT_FALSE(ids.empty());

		const auto is_named = [&ids](const Entry &e){
			return std::find(ids.begin(), ids.end(), e.id) != ids.end();
		};

		for (const auto &i : ids)
			EXPECT_EQ(std::count_if(entries.begin(), entries.end(),
						[&i](const Entry &e){ return e.id == i; }),
				  1) << request;

		if (request.starts_with("playlist/deleteTracks?"sv)) {
			std::erase_if(entries, is_named);
		} else if (request.starts_with("playlist/updateTracksPosition?"sv)) {
			/* counted from 1, in the list as it is before
			   the move */
			const std::size_t before = std::stoul(std::string{GetParameter(request, "insert_before"sv)});
			ASSERT_GE(before, 1U);
			ASSERT_LE(before, entries.size() + 1);

			const std::string target = before <= entries.size()
				? entries[before - 1].id
				: std::string{};
			EXPECT_TRUE(std::find(ids.begin(), ids.end(), target) == ids.end());

			std::vector<Entry> moved;
			for (const auto &i : ids)
				moved.push_back(*std::find_if(entries.begin(), entries.end(),
							      [&i](const Entry &e){ return e.id == i; }));

			std::erase_if(entries, is_named);
			const auto at = std::find_if(entries.begin(), entries.end(),
						     [&target](const Entry &e){ return e.id == target; });
			entries.insert(at, moved.begin(), moved.end());
		} else
			ADD_FAILURE() << request;
	}

	std::vector<std::string> GetEntryIds() const {
		std::vector<std::string> result;
		for (const auto &i : entries)
			result.push_back(i.id);
		return result;
	}

	std::vector<std::string> GetTrackIds() const {
		std::vector<std::string> result;
		for (const auto &i : entries)
			result.push_back(i.track_id);
		return result;
	}
};

} // anonymous namespace

TEST_F(QobuzDatabase, PlaylistEntries)
{
	FakeQobuzPlaylist server;
	server.Add(std::array<std::string, 5>{"a", "b", "c", "d", "e"});

	QobuzPlaylistEntries entries{server.GetEntryIds()};
	EXPECT_EQ(entries.size(), 5U);

	/* the last one to the beginning */
	auto request = entries.Move("42", std::array<std::size_t, 1>{4}, 0);
	EXPECT_EQ(request, "playlist/updateTracksPosition?playlist_id=42&playlist_track_ids=9004&insert_before=1");
	server.Handle(request);
	EXPECT_EQ(server.GetTrackIds(), (std::vector<std::string>{"e", "a", "b", "c", "d"}));
	EXPECT_EQ(entries.GetIds(), server.GetEntryIds());

	/* a block */
	request = entries.Move("42", std::array<std::size_t, 2>{3, 4}, 1);
	EXPECT_EQ(request, "playlist/updateTracksPosition?playlist_id=42&playlist_track_ids=9002,9003&insert_before=2");
	server.Handle(request);
	EXPECT_EQ(server.GetTrackIds(), (std::vector<std::string>{"e", "c", "d", "a", "b"}));
	EXPECT_EQ(entries.GetIds(), server.GetEntryIds());

	/* in any order */
	request = entries.Remove("42", std::array<std::size_t, 2>{0, 3});
	EXPECT_EQ(request, "playlist/deleteTracks?playlist_id=42&playlist_track_ids=9004,9000");
	server.Handle(request);
	EXPECT_EQ(server.GetTrackIds(), (std::vector<std::string>{"c", "d", "b"}));
	EXPECT_EQ(entries.GetIds(), server.GetEntryIds());

	/* new ones are added at the end, and then moved */
	const std::array<std::string, 2> tracks{"x", "y"};
	entries.Append(server.Add(tracks));
	EXPECT_EQ(entries.GetIds(), server.GetEntryIds());

	request = entries.MoveLast("42", 2, 1);
	EXPECT_EQ(request, "playlist/updateTracksPosition?playlist_id=42&playlist_track_ids=9005,9006&insert_before=2");
	server.Handle(request);
	EXPECT_EQ(server.GetTrackIds(), (std::vector<std::string>{"c", "x", "y", "d", "b"}));
	EXPECT_EQ(entries.GetIds(), server.GetEntryIds());
}

/**
 * Whatever a client does with a playlist, the requests must leave the
 * playlist at Qobuz as the client has seen it, with the tracks which
 * it can not see where they were.
 */
TEST_F(QobuzDatabase, PlaylistEditRandom)
{
	using Type = TidalPlaylistChange::Type;

	std::mt19937 r{42};
	const auto random = [&r](std::size_t n){ return std::size_t(r() % n); };

	for (unsigned round = 0; round < 3000; ++round) {
		FakeQobuzPlaylist server;
		std::vector<TidalPlaylistEdit::Item> items;
		std::vector<std::string> client;
		for (std::size_t i = 0, n = random(12); i < n; ++i) {
			/* some tracks are in the playlist twice */
			const auto track_id = std::to_string(random(8));
			const bool visible = random(5) > 0;
			server.Add(std::array<std::string, 1>{visible ? track_id : "hidden"});
			items.push_back({visible ? track_id : "hidden", visible});
			if (visible)
				client.push_back(track_id);
		}

		const std::size_t n_hidden = server.entries.size() - client.size();

		QobuzPlaylistEntries entries{server.GetEntryIds()};
		TidalPlaylistEdit e{std::move(items)};

		for (std::size_t i = 0, n = random(8); i < n; ++i) {
			const std::size_t a = random(client.size() + 1);
			const std::size_t b = a + random(client.size() - a + 1);

			if (random(3) == 0) {
				const std::vector<std::string> ids{"n" + std::to_string(i), "m"};
				e.Insert(a, ids);
				client.insert(std::next(client.begin(), a), ids.begin(), ids.end());
			} else if (random(2) == 0) {
				e.Remove(a, b);
				client.erase(std::next(client.begin(), a), std::next(client.begin(), b));
			} else {
				const std::size_t to = random(client.size() - (b - a) + 1);
				e.Move(a, b, to);
				const std::vector<std::string> tmp{std::next(client.begin(), a), std::next(client.begin(), b)};
				client.erase(std::next(client.begin(), a), std::next(client.begin(), b));
				client.insert(std::next(client.begin(), to), tmp.begin(), tmp.end());
			}
		}

		/* what QobuzPlaylistWrite does with each step */
		for (const auto &c : e.GetChanges(1 + random(5))) {
			switch (c.type) {
			case Type::REMOVE:
				server.Handle(entries.Remove("42", c.indices));
				break;

			case Type::MOVE:
				server.Handle(entries.Move("42", c.indices, c.position));
				break;

			case Type::INSERT:
				entries.Append(server.Add(c.track_ids));
				if (c.position + c.track_ids.size() < entries.size())
					server.Handle(entries.MoveLast("42", c.track_ids.size(),
								       c.position));
				break;
			}

			ASSERT_EQ(entries.GetIds(), server.GetEntryIds());
		}

		auto result = server.GetTrackIds();
		EXPECT_EQ(result.size(), client.size() + n_hidden);
		std::erase(result, "hidden");
		EXPECT_EQ(result, client);
	}
}
