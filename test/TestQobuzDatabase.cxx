// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#include "db/plugins/qobuz/Catalog.hxx"
#include "db/plugins/qobuz/Fetch.hxx"
#include "db/plugins/qobuz/Info.hxx"
#include "db/plugins/qobuz/Names.hxx"
#include "db/plugins/qobuz/Query.hxx"
#include "input/plugins/QobuzJson.hxx"
#include "lib/icu/Init.hxx"
#include "song/Filter.hxx"
#include "song/LightSong.hxx"
#include "song/StringFilter.hxx"
#include "tag/Builder.hxx"
#include "tag/Tag.hxx"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <array>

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

TEST_F(QobuzDatabase, HtmlToText)
{
	using Paragraphs = std::vector<std::string>;

	EXPECT_EQ(QobuzHtmlToText(""sv), Paragraphs{});
	EXPECT_EQ(QobuzHtmlToText(" \n<br />\r\n<p></p> "sv), Paragraphs{});
	EXPECT_EQ(QobuzHtmlToText("plain text"sv), Paragraphs{"plain text"});

	/* inline markup is dropped, and so is the white space around
	   a paragraph */
	EXPECT_EQ(QobuzHtmlToText("A <em>great</em>  album.\t "sv),
		  Paragraphs{"A great album."});
	EXPECT_EQ(QobuzHtmlToText("<p style=\"text-align: justify;\">One.</p><P>Two.<br />Three.</p>"sv),
		  (Paragraphs{"One.", "Two.", "Three."}));

	/* plain text with one paragraph per line */
	EXPECT_EQ(QobuzHtmlToText("One.\r\n\r\nTwo.\n<br />&copy  TiVo"sv),
		  (Paragraphs{"One.", "Two.", "\xc2\xa9 TiVo"}));

	/* character references, with and without semicolon */
	EXPECT_EQ(QobuzHtmlToText("R&amp;B &lt;live&gt; &quot;x&quot;&nbsp;&#233;&#xE9;&#x20AC;"sv),
		  Paragraphs{"R&B <live> \"x\" \xc3\xa9\xc3\xa9\xe2\x82\xac"});
	EXPECT_EQ(QobuzHtmlToText("a\xc2\xa0" "b&#10;c&#0;&#xD800;"sv),
		  Paragraphs{"a b c&#0;&#xD800;"});

	/* neither tags nor character references */
	EXPECT_EQ(QobuzHtmlToText("AT&T, Simon &copyright; 1 < 2 > 0, a <b"sv),
		  Paragraphs{"AT&T, Simon &copyright; 1 < 2 > 0, a <b"});
	EXPECT_EQ(QobuzHtmlToText("x<!-- hidden -->y</unknown>z"sv),
		  Paragraphs{"xyz"});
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
