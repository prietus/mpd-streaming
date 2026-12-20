// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#include "MakeTag.hxx"
#include "db/plugins/tidal/Catalog.hxx"
#include "db/plugins/tidal/Info.hxx"
#include "db/plugins/tidal/Names.hxx"
#include "db/plugins/tidal/PlaylistEdit.hxx"
#include "db/plugins/tidal/Playlists.hxx"
#include "db/plugins/tidal/Query.hxx"
#include "lib/icu/Init.hxx"
#include "song/Filter.hxx"
#include "song/LightSong.hxx"
#include "song/StringFilter.hxx"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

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

class TidalDatabase : public ::testing::Test {
protected:
	void SetUp() override {
		IcuInit();
	}

	void TearDown() override {
		IcuFinish();
	}
};

TEST_F(TidalDatabase, PathSegment)
{
	EXPECT_EQ(MakeTidalPathSegment("Abbey Road"sv), "Abbey Road");
	EXPECT_EQ(MakeTidalPathSegment("AC/DC"sv), "AC\xe2\x88\x95" "DC");
	EXPECT_EQ(MakeTidalPathSegment(" a\nb\t"sv), "a b");
	EXPECT_EQ(MakeTidalPathSegment("Beyonc\xc3\xa9"sv), "Beyonc\xc3\xa9");
	EXPECT_EQ(MakeTidalPathSegment(""sv), "_");
	EXPECT_EQ(MakeTidalPathSegment(" \n "sv), "_");
	EXPECT_EQ(MakeTidalPathSegment("."sv), "_.");
	EXPECT_EQ(MakeTidalPathSegment(".."sv), "_..");
}

TEST_F(TidalDatabase, Names)
{
	const std::array albums{
		TidalAlbum{"1", "X", {"9", "A/B"}, "1976-12-08", false},
		TidalAlbum{"2", "X", {"9", "A/B"}, "1976-12-08", false},
		TidalAlbum{"3", "X", {"9", "A/B"}, "1976-12-08", true},
		TidalAlbum{"4", "Y", {"9", "A/B"}, "", false},
	};

	EXPECT_EQ(MakeTidalNames(albums, true),
		  (std::vector<std::string>{
			  "A\xe2\x88\x95" "B - X (1976) [1]",
			  "A\xe2\x88\x95" "B - X (1976) [2]",
			  "A\xe2\x88\x95" "B - X (1976) [Hi-Res]",
			  "A\xe2\x88\x95" "B - Y",
		  }));

	EXPECT_EQ(MakeTidalNames(albums, false),
		  (std::vector<std::string>{
			  "1976 - X [1]", "1976 - X [2]",
			  "1976 - X [Hi-Res]", "Y",
		  }));
}

TEST_F(TidalDatabase, TrackUri)
{
	EXPECT_EQ(ParseTidalTrackUri("tidal://track/123"sv), "123"sv);
	EXPECT_EQ(ParseTidalTrackUri("tidal://track/"sv), ""sv);
	EXPECT_EQ(ParseTidalTrackUri("tidal://track/12/../3"sv), ""sv);
	EXPECT_EQ(ParseTidalTrackUri("tidal://track/12?a=b"sv), ""sv);
	EXPECT_EQ(ParseTidalTrackUri("tidal://album/123"sv), ""sv);
	EXPECT_EQ(ParseTidalTrackUri("Albums/foo"sv), ""sv);
}

TEST_F(TidalDatabase, Query)
{
	{
		const auto f = ParseFilter({"artist", "Eagles", "album", "Hotel California"});
		const TidalQuery q{f};
		ASSERT_NE(q.artist, nullptr);
		EXPECT_EQ(q.artist->GetValue(), "Eagles");
		ASSERT_NE(q.album, nullptr);
		EXPECT_EQ(q.album->GetValue(), "Hotel California");
		EXPECT_FALSE(q.has_title);
		EXPECT_EQ(q.text, "Eagles Hotel California");
	}

	{
		/* a substring is not an exact artist name */
		const auto f = ParseFilter({"artist", "eagl"}, true);
		const TidalQuery q{f};
		EXPECT_EQ(q.artist, nullptr);
		EXPECT_EQ(q.text, "eagl");
	}

	{
		const auto f = ParseFilter({"((artist == \"A\") AND (albumartist == \"A\") AND (title != \"B\") AND (genre == \"C\"))"});
		const TidalQuery q{f};
		EXPECT_NE(q.artist, nullptr);
		EXPECT_FALSE(q.has_title);
		EXPECT_EQ(q.text, "A");
	}

	{
		const auto f = ParseFilter({"file", "tidal://track/123"});
		EXPECT_EQ(TidalQuery{f}.track_id, "123"sv);
	}

	{
		const auto f = ParseFilter({"genre", "Rock"});
		EXPECT_TRUE(TidalQuery{f}.text.empty());
	}
}

TEST_F(TidalDatabase, QueryIds)
{
	EXPECT_TRUE(IsTidalId("17925106"sv));
	EXPECT_FALSE(IsTidalId(""sv));
	EXPECT_FALSE(IsTidalId("12a"sv));
	EXPECT_FALSE(IsTidalId("123456789012345678901"sv));

	{
		const auto f = ParseFilter({"((TIDAL_ALBUMID == \"123\") AND (title contains \"B\"))"});
		const TidalQuery q{f};
		EXPECT_EQ(q.album_id, "123"sv);
		EXPECT_TRUE(q.artist_id.empty());
		EXPECT_FALSE(q.impossible);
		/* the id is not a text to search for */
		EXPECT_EQ(q.text, "B");
	}

	{
		const auto f = ParseFilter({"tidal_artistid", "45", "album", "X"});
		const TidalQuery q{f};
		EXPECT_EQ(q.artist_id, "45"sv);
		EXPECT_TRUE(q.album_id.empty());
		ASSERT_NE(q.album, nullptr);
		EXPECT_FALSE(q.has_title);
	}

	{
		/* only a complete id can be looked up */
		const auto f = ParseFilter({"tidal_albumid", "12"}, true);
		const TidalQuery q{f};
		EXPECT_TRUE(q.album_id.empty());
		EXPECT_FALSE(q.impossible);
		EXPECT_TRUE(q.text.empty());
	}

	{
		/* songs without an id are not from Tidal */
		const auto f = ParseFilter({"((TIDAL_ALBUMID == \"\") AND (album == \"X\"))"});
		EXPECT_TRUE(TidalQuery{f}.impossible);
	}

	{
		const auto f = ParseFilter({"(TIDAL_ALBUMID != \"\")"});
		const TidalQuery q{f};
		EXPECT_FALSE(q.impossible);
		EXPECT_TRUE(q.album_id.empty());
	}

	{
		const auto f = ParseFilter({"tidal_albumid", "../x"});
		EXPECT_TRUE(TidalQuery{f}.impossible);
	}

	/* songs with an id of Qobuz are not from Tidal, but those
	   without one may be */
	{
		const auto f = ParseFilter({"((QOBUZ_ALBUMID == \"abc\") AND (album == \"X\"))"});
		EXPECT_TRUE(TidalQuery{f}.impossible);
	}

	{
		const auto f = ParseFilter({"(QOBUZ_ARTISTID != \"\")"});
		EXPECT_TRUE(TidalQuery{f}.impossible);
	}

	{
		const auto f = ParseFilter({"((QOBUZ_ALBUMID == \"\") AND (album == \"X\"))"});
		const TidalQuery q{f};
		EXPECT_FALSE(q.impossible);
		EXPECT_EQ(q.text, "X");
	}

	{
		const auto f = ParseFilter({"(QOBUZ_ALBUMID != \"abc\")"});
		EXPECT_FALSE(TidalQuery{f}.impossible);
	}

	{
		const auto tag = MakeTag(TAG_TITLE, "T",
					 TAG_TIDAL_ALBUMID, "123",
					 TAG_TIDAL_ARTISTID, "7",
					 TAG_TIDAL_ARTISTID, "8");
		const LightSong song{"tidal://track/1", tag};

		const auto match = [&song](std::initializer_list<const char *> args,
					   bool fold_case=false){
			const auto f = ParseFilter(args, fold_case);
			return MatchTidalSong(&f, song);
		};

		EXPECT_TRUE(match({"tidal_albumid", "123"}));
		EXPECT_FALSE(match({"tidal_albumid", "12"}));
		EXPECT_TRUE(match({"tidal_artistid", "8"}));
		EXPECT_FALSE(match({"tidal_artistid", "9"}));
		EXPECT_FALSE(match({"(TIDAL_ALBUMID == \"\")"}));
		EXPECT_TRUE(match({"(TIDAL_ALBUMID != \"\")"}));

		/* the ids are not words of the song ("search any") */
		EXPECT_FALSE(match({"any", "123"}, true));
		EXPECT_FALSE(match({"any", "t 8"}, true));
		EXPECT_TRUE(match({"any", "t"}, true));
	}
}

TEST_F(TidalDatabase, Match)
{
	const auto tag = MakeTag(TAG_ARTIST, "Eagles",
				 TAG_TITLE, "Hotel California");
	const LightSong song{"tidal://track/1", tag};

	EXPECT_TRUE(MatchTidalSong(nullptr, song));

	const auto match = [&song](std::initializer_list<const char *> args, bool fold_case){
		const auto f = ParseFilter(args, fold_case);
		return MatchTidalSong(&f, song);
	};

	EXPECT_TRUE(match({"any", "eagles hotel"}, true));
	EXPECT_TRUE(match({"any", "  hotel "}, true));
	EXPECT_FALSE(match({"any", "eagles motel"}, true));

	EXPECT_TRUE(match({"artist", "Eagles"}, false));
	EXPECT_FALSE(match({"artist", "eagles"}, false));
	EXPECT_TRUE(match({"artist", "eagle"}, true));
	EXPECT_FALSE(match({"artist", "Eagles", "title", "Desperado"}, false));

	EXPECT_TRUE(match({"base", "Albums/Foo", "artist", "Eagles"}, false));
	EXPECT_FALSE(match({"base", "Albums/Foo", "artist", "Other"}, false));
}

TEST_F(TidalDatabase, Favorites)
{
	EXPECT_EQ(ParseTidalFavoriteType("album"sv), TidalFavoriteType::ALBUM);
	EXPECT_EQ(ParseTidalFavoriteType("artist"sv), TidalFavoriteType::ARTIST);
	EXPECT_EQ(ParseTidalFavoriteType("track"sv), TidalFavoriteType::TRACK);
	EXPECT_EQ(ParseTidalFavoriteType("mix"sv), TidalFavoriteType::MIX);
	EXPECT_FALSE(ParseTidalFavoriteType("albums"sv));
	EXPECT_FALSE(ParseTidalFavoriteType(""sv));

	{
		const auto r = MakeTidalFavoriteRequest("/users/9"sv, TidalFavoriteType::ALBUM,
							"123"sv, true);
		EXPECT_STREQ(r.method, "POST");
		EXPECT_EQ(r.path, "/users/9/favorites/albums");
		EXPECT_EQ(r.body, "albumId=123");
	}

	{
		const auto r = MakeTidalFavoriteRequest("/users/9"sv, TidalFavoriteType::ARTIST,
							"4768"sv, true);
		EXPECT_EQ(r.path, "/users/9/favorites/artists");
		EXPECT_EQ(r.body, "artistId=4768");
	}

	{
		const auto r = MakeTidalFavoriteRequest("/users/9"sv, TidalFavoriteType::TRACK,
							"5"sv, true);
		EXPECT_EQ(r.path, "/users/9/favorites/tracks");
		EXPECT_EQ(r.body, "trackId=5");
	}

	{
		const auto r = MakeTidalFavoriteRequest("/users/9"sv, TidalFavoriteType::ARTIST,
							"4768"sv, false);
		EXPECT_STREQ(r.method, "DELETE");
		EXPECT_EQ(r.path, "/users/9/favorites/artists/4768");
		EXPECT_TRUE(r.body.empty());
	}

	{
		const auto r = MakeTidalFavoriteRequest("/users/9"sv, TidalFavoriteType::MIX,
							"00ab"sv, true);
		EXPECT_STREQ(r.method, "PUT");
		EXPECT_EQ(r.path, "/v2/favorites/mixes/add?mixIds=00ab&onArtifactNotFound=FAIL");
		EXPECT_TRUE(r.body.empty());
	}

	{
		const auto r = MakeTidalFavoriteRequest("/users/9"sv, TidalFavoriteType::MIX,
							"00ab"sv, false);
		EXPECT_STREQ(r.method, "PUT");
		EXPECT_EQ(r.path, "/v2/favorites/mixes/remove?mixIds=00ab&onArtifactNotFound=FAIL");
	}

	EXPECT_TRUE(IsTidalMixId("0022ed081bc0f608165ce3ac9a891d"sv));
	EXPECT_TRUE(IsTidalMixId("ABCDEF"sv));
	EXPECT_FALSE(IsTidalMixId(""sv));
	EXPECT_FALSE(IsTidalMixId("00ab&x=1"sv));
	EXPECT_FALSE(IsTidalMixId("../x"sv));
	EXPECT_FALSE(IsTidalMixId("xyz"sv));
	EXPECT_FALSE(IsTidalMixId(std::string(65, 'a')));
}

/**
 * Simulates a playlist on the server.
 */
static std::vector<std::string>
ApplyChanges(std::vector<std::string> list,
	     const std::vector<TidalPlaylistChange> &changes)
{
	for (const auto &c : changes) {
		switch (c.type) {
		case TidalPlaylistChange::Type::REMOVE:
			for (auto i = c.indices.rbegin(); i != c.indices.rend(); ++i)
				list.erase(std::next(list.begin(), *i));
			break;

		case TidalPlaylistChange::Type::MOVE:
			EXPECT_LT(c.position, c.indices.front());
			EXPECT_LT(c.indices.back(), list.size());
			std::rotate(std::next(list.begin(), c.position),
				    std::next(list.begin(), c.indices.front()),
				    std::next(list.begin(), c.indices.back() + 1));
			break;

		case TidalPlaylistChange::Type::INSERT:
			EXPECT_LE(c.position, list.size());
			list.insert(std::next(list.begin(), c.position),
				    c.track_ids.begin(), c.track_ids.end());
			break;
		}
	}

	return list;
}

TEST_F(TidalDatabase, PagePath)
{
	EXPECT_TRUE(IsValidTidalPagePath("pages/explore"));
	EXPECT_TRUE(IsValidTidalPagePath("pages/genre_hip_hop"));
	EXPECT_TRUE(IsValidTidalPagePath("pages/data/f2cd0c7e-9d51-4e10-bb8c-6ca14990d4ca"));

	EXPECT_FALSE(IsValidTidalPagePath(""));
	EXPECT_FALSE(IsValidTidalPagePath("pages/"));
	EXPECT_FALSE(IsValidTidalPagePath("pages"));
	EXPECT_FALSE(IsValidTidalPagePath("users/1/favorites"));
	EXPECT_FALSE(IsValidTidalPagePath("/pages/explore"));
	EXPECT_FALSE(IsValidTidalPagePath("pages/../users"));
	EXPECT_FALSE(IsValidTidalPagePath("pages//explore"));
	EXPECT_FALSE(IsValidTidalPagePath("pages/explore?limit=1"));
	EXPECT_FALSE(IsValidTidalPagePath("pages/a b"));
	EXPECT_FALSE(IsValidTidalPagePath("https://example.com/pages/x"));
}

TEST_F(TidalDatabase, Page)
{
	using Type = TidalPageModule::Type;

	const auto page = ParseTidalPage(nlohmann::json::parse(R"({
"title": "Example",
"rows": [
 {"modules": [{"type": "FEATURED_PROMOTIONS", "title": "Featured", "items": [{"type": "ALBUM"}]}]},
 {"modules": [{"type": "MIX_LIST", "title": "Custom mixes", "pagedList": {
   "dataApiPath": "pages/data/a", "totalNumberOfItems": 2,
   "items": [{"id": "001", "title": "Daily"}, {"id": "002", "title": "Videos", "mixType": "VIDEO_DAILY_MIX"}]}}]},
 {"modules": [{"type": "MIX_LIST", "title": "Custom mixes", "pagedList": {
   "dataApiPath": "pages/data/b", "totalNumberOfItems": 7,
   "items": [{"id": "003", "title": "My Mix 1"}]}}]},
 {"modules": [{"type": "VIDEO_LIST", "title": "Videos", "pagedList": {"items": [{"id": 5}]}}]},
 {"modules": [{"type": "ALBUM_LIST", "title": "", "pagedList": {
   "dataApiPath": "pages/data/c", "totalNumberOfItems": 1,
   "items": [{"id": 77, "title": "Low", "releaseDate": "1977-01-14",
              "artists": [{"id": 9, "name": "David Bowie"}]},
             {"title": "no id"}]}}]},
 {"modules": [{"type": "PLAYLIST_LIST", "title": "Essentials", "pagedList": {
   "dataApiPath": "../evil", "totalNumberOfItems": 30,
   "items": [{"uuid": "ee3d10fd-b598-4d69-85ec-1054b8892541", "title": "Blues"}]}}]},
 {"modules": [{"type": "ARTIST_LIST", "title": "Nobody", "pagedList": {"items": []}}]},
 {"modules": [{"type": "TRACK_LIST", "title": "No list"}]},
 {},
 {"modules": [{"type": "PAGE_LINKS_CLOUD", "title": "Genres", "pagedList": {"items": [
   {"title": "Blues", "apiPath": "pages/genre_blues"},
   {"title": "Evil", "apiPath": "pages/x?y=z"},
   {"title": "Videos", "apiPath": "pages/videos"},
   {"title": "No path"}]}}]}
]})"));

	ASSERT_EQ(page.modules.size(), 4u);

	/* both rows of mixes, without the videos */
	const auto &mixes = page.modules[0];
	EXPECT_EQ(mixes.type, Type::MIXES);
	EXPECT_EQ(mixes.title, "Custom mixes");
	ASSERT_EQ(mixes.playlists.size(), 2u);
	EXPECT_EQ(mixes.playlists[0].id, "001");
	EXPECT_EQ(mixes.playlists[0].title, "Daily");
	EXPECT_EQ(mixes.playlists[1].id, "003");
	EXPECT_EQ(mixes.data_paths, (std::vector<std::string>{"pages/data/a", "pages/data/b"}));
	EXPECT_TRUE(mixes.incomplete);

	const auto &albums = page.modules[1];
	EXPECT_EQ(albums.type, Type::ALBUMS);
	EXPECT_TRUE(albums.title.empty());
	ASSERT_EQ(albums.albums.size(), 1u);
	EXPECT_EQ(albums.albums[0].id, "77");
	EXPECT_EQ(albums.albums[0].artist.name, "David Bowie");
	EXPECT_FALSE(albums.incomplete);

	/* a list without a (valid) path can't be completed */
	const auto &playlists = page.modules[2];
	EXPECT_EQ(playlists.type, Type::PLAYLISTS);
	ASSERT_EQ(playlists.playlists.size(), 1u);
	EXPECT_EQ(playlists.playlists[0].id, "ee3d10fd-b598-4d69-85ec-1054b8892541");
	EXPECT_TRUE(playlists.data_paths.empty());
	EXPECT_FALSE(playlists.incomplete);

	const auto &links = page.modules[3];
	EXPECT_EQ(links.type, Type::LINKS);
	EXPECT_EQ(links.title, "Genres");
	ASSERT_EQ(links.playlists.size(), 1u);
	EXPECT_EQ(links.playlists[0].id, "pages/genre_blues");
	EXPECT_EQ(links.playlists[0].title, "Blues");

	/* not a page */
	EXPECT_ANY_THROW(ParseTidalPage(nlohmann::json::parse(R"({"items": []})")));
	EXPECT_TRUE(ParseTidalPage(nlohmann::json::parse(R"({"rows": []})")).modules.empty());
}

TEST_F(TidalDatabase, PageMixed)
{
	using Type = TidalPageModule::Type;

	const auto page = ParseTidalPage(nlohmann::json::parse(R"({
"rows": [
 {"modules": [{"type": "MIXED_TYPES_LIST", "title": "Mixed", "pagedList": {
   "dataApiPath": "pages/data/a", "totalNumberOfItems": 9,
   "items": [
    {"type": "PLAYLIST", "item": {"uuid": "ee3d10fd-b598-4d69-85ec-1054b8892541", "title": "Blues"}},
    {"type": "ALBUM", "item": {"id": 77, "title": "Low"}},
    {"type": "VIDEO", "item": {"id": 5, "title": "Video"}},
    {"type": "MIX", "item": {"id": "001", "title": "Daily"}},
    {"type": "ARTIST", "item": {"id": 9, "name": "David Bowie"}},
    {"type": "ALBUM", "item": {"title": "no id"}},
    {"type": "ALBUM"}
   ]}}]},
 {"modules": [{"type": "MIXED_TYPES_LIST", "title": "Mixed", "pagedList": {
   "items": [{"type": "ALBUM", "item": {"id": 78, "title": "Heroes"}}]}}]}
]})"));

	ASSERT_EQ(page.modules.size(), 2u);

	const auto &mixed = page.modules[0];
	EXPECT_EQ(mixed.type, Type::MIXED);
	EXPECT_TRUE(mixed.typed);
	EXPECT_TRUE(mixed.incomplete);
	ASSERT_EQ(mixed.albums.size(), 1u);
	ASSERT_EQ(mixed.artists.size(), 1u);
	ASSERT_EQ(mixed.playlists.size(), 1u);
	ASSERT_EQ(mixed.mixes.size(), 1u);
	EXPECT_EQ(mixed.mixes[0].id, "001");

	ASSERT_EQ(mixed.order.size(), 4u);
	EXPECT_EQ(mixed.order[0].type, Type::PLAYLISTS);
	EXPECT_EQ(mixed.order[1].type, Type::ALBUMS);
	EXPECT_EQ(mixed.order[2].type, Type::MIXES);
	EXPECT_EQ(mixed.order[3].type, Type::ARTISTS);
	for (const auto &i : mixed.order)
		EXPECT_EQ(i.index, 0u);

	/* only one kind: a plain list, but not merged with the other
	   one of the same name */
	const auto &albums = page.modules[1];
	EXPECT_EQ(albums.type, Type::ALBUMS);
	EXPECT_TRUE(albums.typed);
	EXPECT_TRUE(albums.order.empty());
	ASSERT_EQ(albums.albums.size(), 1u);
	EXPECT_EQ(albums.albums[0].title, "Heroes");
}

TEST_F(TidalDatabase, Home)
{
	using Type = TidalPageModule::Type;

	const auto page = ParseTidalHome(nlohmann::json::parse(R"({
"items": [
 {"type": "SHORTCUT_LIST", "title": "Shortcuts", "items": [
   {"type": "DEEP_LINK", "data": {"id": "x", "title": "Rewind", "url": "https://example.com/"}}]},
 {"type": "HORIZONTAL_LIST", "title": "Custom mixes", "viewAll": "home/pages/DAILY_MIXES/view-all", "items": [
   {"type": "MIX", "data": {"id": "001", "type": "DAILY_MIX", "titleTextInfo": {"text": "My Mix 1"}}},
   {"type": "MIX", "data": {"id": "002", "type": "VIDEO_DAILY_MIX", "titleTextInfo": {"text": "Videos"}}},
   null]},
 {"type": "HORIZONTAL_LIST", "title": "Classic Rock & more",
  "viewAll": "home/pages/BASED_ON_YOUR_INTERESTS_1/view-all?itemId=classic%20rock&rankingToken=6307536040", "items": [
   {"type": "ARTIST", "data": {"id": 16139, "name": "Eagles"}},
   {"type": "PLAYLIST", "data": {"uuid": "3fbb2452-04d8-4624-8bc3-ee08d337788e", "id": 1, "title": "Live Classics"}},
   {"type": "ALBUM", "data": {"id": 77, "title": "Low", "artists": [{"id": 9, "name": "David Bowie"}]}},
   {"type": "PLAYLIST", "data": {"title": "no uuid"}}]},
 {"type": "HORIZONTAL_LIST", "title": "Evil", "viewAll": "home/pages/x/view-all?a=b#c", "items": [
   {"type": "ALBUM", "data": {"id": 78, "title": "Heroes"}}]},
 {"type": "HORIZONTAL_LIST", "title": "Elsewhere", "viewAll": "users/1/view-all", "items": [
   {"type": "ARTIST", "data": {"id": 9, "name": "David Bowie"}}]},
 {"type": "TRACK_LIST", "title": "No items"},
 "garbage"
]})"));

	ASSERT_EQ(page.modules.size(), 4u);

	const auto &mixes = page.modules[0];
	EXPECT_EQ(mixes.type, Type::MIXES);
	EXPECT_EQ(mixes.title, "Custom mixes");
	ASSERT_EQ(mixes.playlists.size(), 1u);
	EXPECT_EQ(mixes.playlists[0].id, "001");
	EXPECT_EQ(mixes.playlists[0].title, "My Mix 1");
	EXPECT_TRUE(mixes.mixes.empty());
	EXPECT_EQ(mixes.view_all, "home/pages/DAILY_MIXES/view-all");
	EXPECT_TRUE(mixes.incomplete);

	const auto &mixed = page.modules[1];
	EXPECT_EQ(mixed.type, Type::MIXED);
	ASSERT_EQ(mixed.order.size(), 3u);
	EXPECT_EQ(mixed.order[0].type, Type::ARTISTS);
	EXPECT_EQ(mixed.order[1].type, Type::PLAYLISTS);
	EXPECT_EQ(mixed.order[2].type, Type::ALBUMS);
	EXPECT_EQ(mixed.playlists[0].id, "3fbb2452-04d8-4624-8bc3-ee08d337788e");
	EXPECT_EQ(mixed.albums[0].artist.name, "David Bowie");
	EXPECT_EQ(mixed.view_all, "home/pages/BASED_ON_YOUR_INTERESTS_1/view-all?itemId=classic%20rock&rankingToken=6307536040");

	/* paths which must not be inserted into a URL */
	for (const auto i : {2, 3}) {
		EXPECT_TRUE(page.modules[i].view_all.empty());
		EXPECT_FALSE(page.modules[i].incomplete);
	}

	EXPECT_EQ(page.modules[2].type, Type::ALBUMS);
	EXPECT_EQ(page.modules[3].type, Type::ARTISTS);

	/* the other format */
	EXPECT_ANY_THROW(ParseTidalHome(nlohmann::json::parse(R"({"rows": []})")));
}

TEST_F(TidalDatabase, FavoriteMixes)
{
	std::string cursor = "old";

	const auto mixes = ParseTidalFavoriteMixes(nlohmann::json::parse(R"({
"cursor": "abc",
"items": [
 {"id": "001", "mixType": "ARTIST_MIX", "title": "Eagles", "subTitle": "Artist Radio"},
 {"id": "002", "mixType": "VIDEO_DAILY_MIX", "title": "Videos"},
 {"id": "003", "titleTextInfo": {"text": "My Mix 1"}},
 {"type": "MIX", "data": {"id": "004", "title": "Wrapped"}},
 {"title": "no id"},
 7
]})"), cursor);

	EXPECT_EQ(cursor, "abc");
	ASSERT_EQ(mixes.size(), 3u);
	EXPECT_EQ(mixes[0].id, "001");
	EXPECT_EQ(mixes[0].title, "Eagles");
	EXPECT_EQ(mixes[1].id, "003");
	EXPECT_EQ(mixes[1].title, "My Mix 1");
	EXPECT_EQ(mixes[2].id, "004");

	EXPECT_TRUE(ParseTidalFavoriteMixes(nlohmann::json::parse(R"({"cursor": null, "items": []})"), cursor).empty());
	EXPECT_TRUE(cursor.empty());
}

TEST_F(TidalDatabase, PlaylistEditCoalesce)
{
	/* "x" is not visible */
	const std::vector<TidalPlaylistEdit::Item> items{
		{"a", true}, {"x", false}, {"b", true}, {"c", true}, {"d", true},
	};

	{
		TidalPlaylistEdit e{std::vector{items}};
		EXPECT_EQ(e.size(), 4U);
		EXPECT_TRUE(e.GetChanges(50).empty());

		/* many commands, one request */
		for (const std::string i : {"e", "f", "g"})
			e.Append({&i, 1});
		const auto c = e.GetChanges(50);
		ASSERT_EQ(c.size(), 1U);
		EXPECT_EQ(c.front().position, 5U);
		EXPECT_EQ(c.front().track_ids, (std::vector<std::string>{"e", "f", "g"}));
	}

	{
		TidalPlaylistEdit e{std::vector{items}};
		e.Remove(3, 4);
		e.Remove(1, 2);
		const auto c = e.GetChanges(50);
		ASSERT_EQ(c.size(), 1U);
		EXPECT_EQ(c.front().indices, (std::vector<std::size_t>{2, 4}));
	}

	{
		/* first to last */
		TidalPlaylistEdit e{std::vector{items}};
		e.Move(0, 1, 3);
		EXPECT_EQ(e.GetChanges(50).size(), 1U);
	}

	{
		TidalPlaylistEdit e{std::vector{items}};
		EXPECT_THROW(e.Remove(4, 5), std::out_of_range);
		EXPECT_THROW(e.Move(0, 1, 4), std::out_of_range);
		EXPECT_THROW(e.Move(2, 1, 0), std::out_of_range);
		EXPECT_THROW(e.Insert(5, {}), std::out_of_range);
		e.Insert(4, {});
		EXPECT_TRUE(e.GetChanges(50).empty());
		e.Clear();
		EXPECT_EQ(e.GetChanges(2).size(), 3U);
	}
}

TEST_F(TidalDatabase, PlaylistEditRandom)
{
	std::mt19937 r{42};
	const auto random = [&r](std::size_t n){ return std::size_t(r() % n); };

	for (unsigned round = 0; round < 3000; ++round) {
		std::vector<TidalPlaylistEdit::Item> items;
		std::vector<std::string> server, client;
		for (std::size_t i = 0, n = random(12); i < n; ++i) {
			const bool visible = random(5) > 0;
			items.push_back({std::to_string(i), visible});
			server.push_back(std::to_string(i));
			if (visible)
				client.push_back(std::to_string(i));
		}

		const auto is_hidden = [items](const std::string &id){
			return std::any_of(items.begin(), items.end(), [&id](const auto &i){
				return i.track_id == id && !i.visible;
			});
		};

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

		EXPECT_EQ(e.size(), client.size());

		auto result = ApplyChanges(server, e.GetChanges(1 + random(5)));
		const std::size_t n_hidden = std::count_if(server.begin(), server.end(), is_hidden);
		EXPECT_EQ(result.size(), client.size() + n_hidden);
		std::erase_if(result, is_hidden);
		EXPECT_EQ(result, client);
	}
}

[[gnu::pure]]
static std::string
ToString(const TidalInfo &info)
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

TEST_F(TidalDatabase, StripLinks)
{
	EXPECT_EQ(StripTidalLinks(""sv), "");
	EXPECT_EQ(StripTidalLinks("plain text"sv), "plain text");
	EXPECT_EQ(StripTidalLinks("[wimpLink albumId=\"145963503\"]Kind of Blue[/wimpLink] by [wimpLink artistId=\"55\"]Miles Davis[/wimpLink]."sv),
		  "Kind of Blue by Miles Davis.");
	EXPECT_EQ(StripTidalLinks("[wimpLink]x[/wimpLink]"sv), "x");

	/* other brackets stay */
	EXPECT_EQ(StripTidalLinks("it. [Sony Japan released the CD in 2002.] ~ a[0]"sv),
		  "it. [Sony Japan released the CD in 2002.] ~ a[0]");
	EXPECT_EQ(StripTidalLinks("[wimpLinks]x [wimpLink artistId=\"1\" unfinished"sv),
		  "[wimpLinks]x [wimpLink artistId=\"1\" unfinished");
}

TEST_F(TidalDatabase, AlbumInfo)
{
	const auto album = nlohmann::json::parse(R"json({
		"id": 655910, "title": "Kind Of Blue", "version": "Legacy Edition",
		"duration": 2726, "numberOfTracks": 5, "numberOfVolumes": 1,
		"releaseDate": "1959-08-17",
		"copyright": "Originally released 1959",
		"type": "ALBUM", "upc": "5099749522428",
		"audioQuality": "LOSSLESS",
		"mediaMetadata": {"tags": ["LOSSLESS", "HIRES_LOSSLESS"]},
		"artist": {"id": 55, "name": "Miles Davis", "type": "MAIN"},
		"artists": [
			{"id": 55, "name": "Miles Davis", "type": "MAIN"},
			{"id": 9042, "name": "John Coltrane", "type": "FEATURED"}
		]
	})json");
	const auto review = nlohmann::json::parse(R"json({
		"source": "TiVo",
		"text": "[wimpLink albumId=\"655910\"]Kind of Blue[/wimpLink] towers above its peers.<br/>It is <b>the</b> jazz album. [Sony released it.]",
		"summary": ""
	})json");

	EXPECT_EQ(ToString(ParseTidalAlbumInfo(album, review)),
		  "title: Kind Of Blue (Legacy Edition)\n"
		  "artist: Miles Davis\n"
		  "TIDAL_ARTISTID: 55\n"
		  "date: 1959-08-17\n"
		  "type: album\n"
		  "tracks: 5\n"
		  "discs: 1\n"
		  "duration: 2726\n"
		  "quality: HI_RES_LOSSLESS\n"
		  "upc: 5099749522428\n"
		  "copyright: Originally released 1959\n"
		  "source: TiVo\n"
		  "description: Kind of Blue towers above its peers.\n"
		  "description: It is the jazz album. [Sony released it.]\n");

	/* no review (that request has failed), no list of artists,
	   CD quality */
	EXPECT_EQ(ToString(ParseTidalAlbumInfo(nlohmann::json::parse(R"json({
		"title": "Aja", "type": "EP", "audioQuality": "LOSSLESS",
		"mediaMetadata": {"tags": ["LOSSLESS"]},
		"artist": {"id": 7, "name": "Steely Dan"}
	})json"), nlohmann::json{})),
		  "title: Aja\n"
		  "artist: Steely Dan\n"
		  "TIDAL_ARTISTID: 7\n"
		  "type: ep\n"
		  "quality: LOSSLESS\n");

	/* a review without text is nothing */
	EXPECT_EQ(ToString(ParseTidalAlbumInfo(nlohmann::json::parse(R"json({"title": "Aja"})json"),
					       nlohmann::json::parse(R"json({"source": "TiVo", "text": " ", "summary": null})json"))),
		  "title: Aja\n");

	EXPECT_TRUE(ParseTidalAlbumInfo(nlohmann::json::parse("{}"), nlohmann::json{}).empty());
}

TEST_F(TidalDatabase, ArtistInfo)
{
	const auto artist = nlohmann::json::parse(R"json({
		"id": 55, "name": "Miles Davis",
		"picture": "e11debbb-a25d-4410-9dc0-bb6114ddff30"
	})json");
	const auto bio = nlohmann::json::parse(R"json({
		"source": "TiVo",
		"text": "He played the trumpet. <br/>Davis was the son of a dental surgeon. ~ William Ruhlmann",
		"summary": ""
	})json");
	const auto similar = nlohmann::json::parse(R"json({
		"limit": 50, "totalNumberOfItems": 3,
		"items": [
			{"id": 10442, "name": "Cannonball Adderley"},
			{"id": 1, "name": " "},
			{"name": "No id"},
			"malformed",
			{"id": 1070, "name": "Charles Mingus"}
		]
	})json");

	EXPECT_EQ(ToString(ParseTidalArtistInfo(artist, bio, similar)),
		  "name: Miles Davis\n"
		  "image: https://resources.tidal.com/images/e11debbb/a25d/4410/9dc0/bb6114ddff30/750x750.jpg\n"
		  "source: TiVo\n"
		  "biography: He played the trumpet.\n"
		  "biography: Davis was the son of a dental surgeon. ~ William Ruhlmann\n"
		  "similar: Cannonball Adderley\n"
		  "TIDAL_ARTISTID: 10442\n"
		  "similar: Charles Mingus\n"
		  "TIDAL_ARTISTID: 1070\n");

	/* neither a biography nor similar artists, and a picture
	   which is not an id */
	EXPECT_EQ(ToString(ParseTidalArtistInfo(nlohmann::json::parse(R"json({
		"name": "Nobody", "picture": "../../evil"
	})json"), nlohmann::json{}, nlohmann::json{})),
		  "name: Nobody\n");

	EXPECT_EQ(ToString(ParseTidalArtistInfo(nlohmann::json::parse(R"json({
		"name": "Nobody", "picture": null
	})json"), nlohmann::json::parse(R"json({"text": null})json"),
						nlohmann::json::parse(R"json({"items": []})json"))),
		  "name: Nobody\n");
}

TEST_F(TidalDatabase, TrackInfo)
{
	const auto track = nlohmann::json::parse(R"json({
		"id": 1730142, "title": "So What", "version": "Mono",
		"copyright": "Originally released 1959",
		"bpm": 137, "key": "D", "keyScale": "MINOR",
		"isrc": "USSM15900113",
		"audioQuality": "LOSSLESS",
		"mediaMetadata": {"tags": ["LOSSLESS"]},
		"artist": {"id": 55, "name": "Miles Davis"},
		"album": {"id": 655910, "title": "Kind Of Blue"}
	})json");
	const auto credits = nlohmann::json::parse(R"json([
		{"type": "Producer", "contributors": [{"name": "Irving Townsend"}]},
		{"type": "Composer", "contributors": [{"name": "Miles Davis", "id": 55}]},
		{"type": "Associated Performer", "contributors": [
			{"name": "Miles Davis", "id": 55},
			{"name": "John Coltrane", "id": 9042}
		]},
		{"type": "Trumpet", "contributors": [{"name": "Miles Davis", "id": 55}]},
		{"type": "Trumpet", "contributors": [{"name": "Miles Davis"}, {"name": ""}]},
		{"type": "", "contributors": [{"name": "Nobody"}]},
		{"type": "Tenor Saxophone", "contributors": null},
		"malformed"
	])json");

	EXPECT_EQ(ToString(ParseTidalTrackInfo(track, credits)),
		  "title: So What (Mono)\n"
		  "artist: Miles Davis\n"
		  "TIDAL_ALBUMID: 655910\n"
		  "quality: LOSSLESS\n"
		  "isrc: USSM15900113\n"
		  "copyright: Originally released 1959\n"
		  "bpm: 137\n"
		  "key: D minor\n"
		  "performer: Irving Townsend\n"
		  "role: Producer\n"
		  "performer: Miles Davis\n"
		  "role: Composer\n"
		  "role: Associated Performer\n"
		  "role: Trumpet\n"
		  "performer: John Coltrane\n"
		  "role: Associated Performer\n");

	/* the credits could not be loaded */
	EXPECT_EQ(ToString(ParseTidalTrackInfo(nlohmann::json::parse(R"json({
		"title": "Aja", "key": null, "bpm": null
	})json"), nlohmann::json{})),
		  "title: Aja\n");
}

TEST_F(TidalDatabase, Lyrics)
{
	const auto lyrics = nlohmann::json::parse(R"json({
		"trackId": 43719967, "lyricsProvider": "MUSIXMATCH",
		"lyrics": "\nSatellite's gone\r\nup to the skies\n\n\nThis satellite of love\n\n",
		"subtitles": "[00:03.94] Satellite's gone\n[00:15.78] up to the skies\n\n[00:39.87] This satellite of love\n"
	})json");

	EXPECT_EQ(ToString(ParseTidalLyrics(lyrics)),
		  "provider: MUSIXMATCH\n"
		  "synced: [00:03.94] Satellite's gone\n"
		  "synced: [00:15.78] up to the skies\n"
		  "synced: [00:39.87] This satellite of love\n"
		  "text: Satellite's gone\n"
		  "text: up to the skies\n"
		  "text: \n"
		  "text: \n"
		  "text: This satellite of love\n");

	/* not all lyrics have the time of each line */
	EXPECT_EQ(ToString(ParseTidalLyrics(nlohmann::json::parse(R"json({
		"lyricsProvider": "MUSIXMATCH", "lyrics": "One line", "subtitles": null
	})json"))),
		  "provider: MUSIXMATCH\n"
		  "text: One line\n");

	EXPECT_TRUE(ParseTidalLyrics(nlohmann::json::parse(R"json({
		"lyricsProvider": "MUSIXMATCH", "lyrics": null, "subtitles": ""
	})json")).empty());
}
