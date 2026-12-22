// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#include "Catalog.hxx"
#include "Cache.hxx"
#include "Fetch.hxx"
#include "PendingFetch.hxx"
#include "event/PendingOperation.hxx"
#include "input/plugins/QobuzClient.hxx"
#include "input/plugins/QobuzInputPlugin.hxx"
#include "input/plugins/QobuzJson.hxx"
#include "lib/curl/Escape.hxx"
#include "util/ByteSizes.hxx"
#include "util/CharUtil.hxx"
#include "util/Domain.hxx"
#include "util/Exception.hxx"
#include "util/StringCompare.hxx"
#include "Log.hxx"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <stdexcept>

using std::string_view_literals::operator""sv;
using namespace QobuzJson;

static constexpr Domain qobuz_db_domain("qobuz_db");

/**
 * By default, do not load more than this number of items from one
 * list.
 */
static constexpr std::size_t MAX_ITEMS = 10000;

/**
 * The number of items per request for the user's collection and for
 * the tracks of an album or a playlist.  This is the largest number
 * Qobuz accepts.
 */
static constexpr std::size_t PAGE_SIZE = 500;

static constexpr std::size_t FEATURED_PAGE_SIZE = 50;
static constexpr std::size_t MAX_FEATURED = 200;

/**
 * Qobuz returns no more than this number of its own playlists at a
 * time.  Some categories have several hundred.
 */
static constexpr std::size_t FEATURED_PLAYLISTS_PAGE_SIZE = 100;
static constexpr std::size_t MAX_FEATURED_PLAYLISTS = 500;

/**
 * The names of the playlist categories are shown in this language,
 * like the names of all other directories.
 */
static constexpr auto TAG_LANGUAGE = "en"sv;

/**
 * Qobuz does not send more than this number of an artist's releases
 * at a time.
 */
static constexpr std::size_t RELEASES_PAGE_SIZE = 100;

/**
 * Do not load more than this number of releases of one kind for an
 * artist.
 */
static constexpr std::size_t MAX_ARTIST_RELEASES = 500;

/**
 * Do not load more than this number of albums of a label (some have
 * tens of thousands); Qobuz sends this many in one response.
 */
static constexpr std::size_t MAX_LABEL_ALBUMS = 500;

static constexpr std::size_t SEARCH_TRACKS = 100;
static constexpr std::size_t SEARCH_ALBUMS = 50;
static constexpr std::size_t SEARCH_ARTISTS = 20;

/**
 * The number of similar artists to ask for.
 */
static constexpr std::size_t SIMILAR_ARTISTS = 20;

static constexpr std::size_t MAX_CACHE_SIZE = 64_MiB;
static constexpr std::size_t MAX_IMAGE_CACHE_SIZE = 32_MiB;

static QobuzClient &
GetClient()
{
	auto *client = GetQobuzClient();
	if (client == nullptr)
		throw std::runtime_error{"The Qobuz input plugin is not configured"};

	return *client;
}

bool
IsQobuzId(std::string_view s) noexcept
{
	return !s.empty() && s.size() <= 40 &&
		std::all_of(s.begin(), s.end(), IsAlphaNumericASCII);
}

std::string_view
ParseQobuzTrackUri(std::string_view uri) noexcept
{
	if (!SkipPrefix(uri, "qobuz://track/"sv) || !IsQobuzId(uri))
		return {};

	return uri;
}

static QobuzArtist
ParseArtist(const nlohmann::json &j)
{
	return {GetId(j), std::string{GetName(j)}};
}

static QobuzAlbum
ParseAlbum(const nlohmann::json &j)
{
	QobuzAlbum album;
	album.id = GetId(j);
	if (!IsQobuzId(album.id))
		throw std::runtime_error{"Malformed album from Qobuz"};

	album.title = GetTitle(j);

	if (const auto *artist = GetObject(j, "artist"sv))
		album.artist = ParseArtist(*artist);

	album.date = GetDate(j);
	album.hires = IsHires(j);
	return album;
}

/**
 * @param album the album which contains this track; if nullptr, then
 * the track has an "album" object
 */
static QobuzTrack
ParseTrack(const nlohmann::json &j, const nlohmann::json *album=nullptr)
{
	const auto id = GetId(j);
	if (!IsQobuzId(id))
		throw std::runtime_error{"Malformed track from Qobuz"};

	return {fmt::format("qobuz://track/{}"sv, id), MakeTrackTag(j, album)};
}

/**
 * Parse all items which can be played; malformed ones are skipped.
 */
template<typename F>
static auto
ParseItems(std::span<const nlohmann::json> items, F &&f)
{
	std::vector<decltype(f(items.front()))> result;
	result.reserve(items.size());

	for (const auto &i : items) {
		if (!IsStreamable(i))
			continue;

		try {
			result.emplace_back(f(i));
		} catch (...) {
			FmtDebug(qobuz_db_domain, "Skipping an item: {}",
				 GetFullMessage(std::current_exception()));
		}
	}

	return result;
}

static std::vector<QobuzAlbum>
ParseAlbums(std::span<const nlohmann::json> items)
{
	return ParseItems(items, ParseAlbum);
}

static std::vector<QobuzArtist>
ParseArtists(std::span<const nlohmann::json> items)
{
	auto artists = ParseItems(items, ParseArtist);
	std::erase_if(artists, [](const auto &i){
		return !IsQobuzId(i.id);
	});
	return artists;
}

/**
 * @param user_id the id of the user, to find out which playlists are
 * their own; empty if that does not matter
 */
static std::vector<QobuzPlaylist>
ParsePlaylists(std::span<const nlohmann::json> items,
	       std::string_view user_id={})
{
	auto playlists = ParseItems(items, [user_id](const auto &j){
		QobuzPlaylist playlist{GetId(j), std::string{GetString(j, "name"sv)}};
		if (const auto *owner = GetObject(j, "owner"sv);
		    owner != nullptr && !user_id.empty())
			playlist.own = GetId(*owner) == user_id;
		return playlist;
	});
	std::erase_if(playlists, [](const auto &i){
		return !IsQobuzId(i.id);
	});
	return playlists;
}

/**
 * @param album see ParseTrack()
 */
static std::vector<QobuzTrack>
ParseTracks(std::span<const nlohmann::json> items,
	    const nlohmann::json *album=nullptr)
{
	return ParseItems(items, [album](const auto &j){
		return ParseTrack(j, album);
	});
}

/**
 * Parse a response and check its basic structure.
 *
 * Throws on error.
 */
static nlohmann::json
ParseResponse(std::string_view s)
{
	auto j = nlohmann::json::parse(s);
	if (!j.is_object())
		throw std::runtime_error{"Malformed response from Qobuz"};

	return j;
}

/**
 * Returns the object which contains "items".
 *
 * @param key the name of that object or empty if it is the response
 * itself
 */
static const nlohmann::json &
GetList(const nlohmann::json &j, std::string_view key)
{
	if (key.empty())
		return j;

	const auto *list = GetObject(j, key);
	if (list == nullptr)
		throw std::runtime_error{"Malformed response from Qobuz"};

	return *list;
}

static std::span<const nlohmann::json>
GetItems(const nlohmann::json &j, std::string_view key)
{
	const auto &list = GetList(j, key);
	const auto i = list.find("items"sv);
	if (i == list.end() || !i->is_array())
		throw std::runtime_error{"Malformed response from Qobuz"};

	return i->get_ref<const nlohmann::json::array_t &>();
}

/**
 * Determine the total number of items in a list which may be larger
 * than this page.
 */
static std::size_t
GetTotal(const nlohmann::json &j, std::string_view key)
{
	return GetUnsigned(GetList(j, key), "total"sv);
}

QobuzCatalog::QobuzCatalog(EventLoop &_event_loop) noexcept
	:event_loop(_event_loop),
	 cache(std::make_shared<QobuzResponseCache>(MAX_CACHE_SIZE)),
	 image_cache(std::make_shared<QobuzResponseCache>(MAX_IMAGE_CACHE_SIZE))
{
}

QobuzCatalog::~QobuzCatalog() noexcept = default;

void
QobuzCatalog::Clear() noexcept
{
	cache->Clear();
}

std::vector<nlohmann::json>
QobuzCatalog::Load(std::span<const std::string> paths)
{
	const auto now = std::chrono::steady_clock::now();

	std::vector<std::string> missing;
	for (const auto &i : paths)
		if (cache->Find(i, now) == nullptr &&
		    /* the same request may be listed twice */
		    std::find(missing.begin(), missing.end(), i) == missing.end())
			missing.push_back(i);

	if (!missing.empty() && ScopeAllowPending::IsAllowed())
		throw OperationPending{
			std::make_shared<QobuzPendingFetch>(event_loop, GetClient(),
							    cache, std::move(missing)),
		};

	if (!missing.empty()) {
		auto responses = QobuzFetch(GetClient(), missing,
					    QOBUZ_FETCH_TIMEOUT);
		cache->Put(missing, responses, now);
	}

	std::vector<nlohmann::json> result(paths.size());
	std::exception_ptr error;
	std::size_t n_errors = 0;

	for (std::size_t i = 0; i < paths.size(); ++i) {
		try {
			const auto *item = cache->Find(paths[i], now);
			if (item == nullptr)
				/* evicted by one of the Put() calls
				   above, which happens only if the
				   responses are huge */
				throw std::runtime_error{"Too much data from Qobuz"};

			if (item->error)
				std::rethrow_exception(item->error);

			result[i] = ParseResponse(item->body);
		} catch (...) {
			error = std::current_exception();
			++n_errors;
		}
	}

	if (n_errors > 0 && n_errors == paths.size())
		std::rethrow_exception(error);

	if (n_errors > 0 &&
	    /* log this only once, not each time a suspended command
	       is repeated */
	    !ScopeAllowPending::IsAllowed())
		FmtWarning(qobuz_db_domain, "{} of {} requests have failed: {}",
			   n_errors, paths.size(),
			   GetFullMessage(error));

	return result;
}

nlohmann::json
QobuzCatalog::Load(std::string path)
{
	return std::move(Load(std::span<const std::string>{&path, 1}).front());
}

static std::string
MakePagePath(std::string_view path, std::size_t page_size, std::size_t offset)
{
	const char separator = path.find('?') == path.npos ? '?' : '&';
	return fmt::format("{}{}limit={}&offset={}"sv,
			   path, separator, page_size, offset);
}

std::vector<nlohmann::json>
QobuzCatalog::LoadItems(std::string_view path, std::string_view key,
			std::size_t page_size, std::size_t max_items)
{
	const auto make_path = [path, page_size](std::size_t offset){
		return MakePagePath(path, page_size, offset);
	};

	const auto first = Load(make_path(0));
	const auto first_items = GetItems(first, key);
	std::vector<nlohmann::json> result{first_items.begin(), first_items.end()};

	const std::size_t total = std::min(GetTotal(first, key), max_items);

	std::vector<std::string> paths;
	for (std::size_t offset = page_size; offset < total; offset += page_size)
		paths.emplace_back(make_path(offset));

	if (!paths.empty())
		for (const auto &page : Load(paths))
			if (!page.is_null())
				for (const auto &i : GetItems(page, key))
					result.push_back(i);

	if (result.size() > max_items)
		result.resize(max_items);

	return result;
}

std::vector<QobuzAlbum>
QobuzCatalog::GetFavoriteAlbums()
{
	return ParseAlbums(LoadItems("favorite/getUserFavorites?type=albums"sv,
				     "albums"sv, PAGE_SIZE, MAX_ITEMS));
}

std::vector<QobuzArtist>
QobuzCatalog::GetFavoriteArtists()
{
	return ParseArtists(LoadItems("favorite/getUserFavorites?type=artists"sv,
				      "artists"sv, PAGE_SIZE, MAX_ITEMS));
}

std::vector<QobuzTrack>
QobuzCatalog::GetFavoriteTracks()
{
	return ParseTracks(LoadItems("favorite/getUserFavorites?type=tracks"sv,
				     "tracks"sv, PAGE_SIZE, MAX_ITEMS));
}

static constexpr auto PLAYLISTS_PATH = "playlist/getUserPlaylists"sv;

std::string
MakeQobuzPlaylistsRequest() noexcept
{
	return MakePagePath(PLAYLISTS_PATH, PAGE_SIZE, 0);
}

std::vector<QobuzPlaylist>
ParseQobuzPlaylists(const nlohmann::json &response)
{
	return ParsePlaylists(GetItems(response, "playlists"sv));
}

std::vector<QobuzPlaylist>
QobuzCatalog::GetPlaylists()
{
	const auto items = LoadItems(PLAYLISTS_PATH, "playlists"sv,
				     PAGE_SIZE, MAX_ITEMS);

	/* each page tells who the user is; the first one is in the
	   cache now */
	std::string user_id;
	const auto first = Load(MakeQobuzPlaylistsRequest());
	if (const auto *user = GetObject(first, "user"sv))
		user_id = GetId(*user);

	return ParsePlaylists(items, user_id);
}

/**
 * Determine the name of a playlist category.  Its attribute
 * "name_json" is a string which contains a JSON object with one name
 * for each language.
 */
static std::string
ParseTagName(const nlohmann::json &j, std::string_view slug)
{
	try {
		const auto names = nlohmann::json::parse(GetString(j, "name_json"sv));
		if (names.is_object())
			if (const auto name = GetString(names, TAG_LANGUAGE);
			    !name.empty())
				return std::string{name};
	} catch (const nlohmann::json::exception &) {
	}

	return std::string{slug};
}

std::vector<QobuzPlaylistTag>
QobuzCatalog::GetPlaylistTags()
{
	const auto j = Load(std::string{"playlist/getTags"sv});
	const auto tags = j.find("tags"sv);
	if (tags == j.end() || !tags->is_array())
		throw std::runtime_error{"Malformed response from Qobuz"};

	std::vector<QobuzPlaylistTag> result;
	for (const auto &i : *tags) {
		if (!i.is_object())
			continue;

		const auto slug = GetString(i, "slug"sv);
		if (slug.empty())
			continue;

		result.push_back(QobuzPlaylistTag{
			std::string{slug},
			ParseTagName(i, slug),
		});
	}

	return result;
}

std::vector<QobuzPlaylist>
QobuzCatalog::GetFeaturedPlaylists(std::string_view tag)
{
	auto path = std::string{"playlist/getFeatured?type=editor-picks"sv};
	if (!tag.empty())
		path += fmt::format("&tags={}"sv, CurlEscapeUriPath(tag));

	return ParsePlaylists(LoadItems(path, "playlists"sv,
					FEATURED_PLAYLISTS_PAGE_SIZE,
					MAX_FEATURED_PLAYLISTS));
}

std::vector<QobuzAlbum>
QobuzCatalog::GetFeaturedAlbums(std::string_view type)
{
	return ParseAlbums(LoadItems(fmt::format("album/getFeatured?type={}"sv,
						 CurlEscapeUriPath(type)),
				     "albums"sv,
				     FEATURED_PAGE_SIZE, MAX_FEATURED));
}

static constexpr std::string_view
ToString(QobuzReleaseType type) noexcept
{
	switch (type) {
	case QobuzReleaseType::ALBUM:
		break;

	case QobuzReleaseType::LIVE:
		return "live"sv;

	case QobuzReleaseType::COMPILATION:
		return "compilation"sv;

	case QobuzReleaseType::SINGLE:
		return "epSingle"sv;
	}

	return "album"sv;
}

static void
CheckId(std::string_view id)
{
	if (!IsQobuzId(id))
		throw std::invalid_argument{"Malformed Qobuz id"};
}

std::vector<QobuzAlbum>
QobuzCatalog::GetLabelAlbums(std::string_view label_id)
{
	CheckId(label_id);

	return ParseAlbums(LoadItems(fmt::format("label/get?label_id={}&extra=albums"sv,
						 label_id),
				     "albums"sv,
				     MAX_LABEL_ALBUMS, MAX_LABEL_ALBUMS));
}

std::vector<QobuzAlbum>
QobuzCatalog::GetArtistReleases(std::string_view artist_id,
				QobuzReleaseType type)
{
	CheckId(artist_id);

	std::vector<QobuzAlbum> result;

	/* this list does not tell its length, therefore the pages
	   cannot be requested concurrently */
	for (std::size_t offset = 0; offset < MAX_ARTIST_RELEASES;
	     offset += RELEASES_PAGE_SIZE) {
		const auto j = Load(fmt::format("artist/getReleasesList?artist_id={}&release_type={}&sort=release_date&order=desc&track_size=1&limit={}&offset={}"sv,
						artist_id, ToString(type),
						RELEASES_PAGE_SIZE, offset));

		const auto items = GetItems(j, {});
		for (auto &i : ParseAlbums(items))
			result.emplace_back(std::move(i));

		const auto more = j.find("has_more"sv);
		if (items.empty() || more == j.end() ||
		    !more->is_boolean() || !more->get<bool>())
			break;
	}

	return result;
}

static std::string
MakeAlbumPath(std::string_view album_id, std::size_t offset=0)
{
	return fmt::format("album/get?album_id={}&limit={}&offset={}"sv,
			   album_id, PAGE_SIZE, offset);
}

QobuzAlbum
QobuzCatalog::GetAlbum(std::string_view album_id)
{
	CheckId(album_id);

	return ParseAlbum(Load(MakeAlbumPath(album_id)));
}

std::vector<QobuzTrack>
QobuzCatalog::GetAlbumTracks(std::span<const QobuzAlbum> albums)
{
	if (albums.empty())
		return {};

	std::vector<std::string> paths;
	paths.reserve(albums.size());
	for (const auto &i : albums) {
		CheckId(i.id);
		paths.emplace_back(MakeAlbumPath(i.id));
	}

	const auto responses = Load(paths);

	/* very long albums (e.g. complete editions) have more than
	   one page */
	std::vector<std::string> more_paths;
	std::vector<std::size_t> more_albums;

	for (std::size_t i = 0; i < responses.size(); ++i) {
		if (responses[i].is_null() ||
		    GetObject(responses[i], "tracks"sv) == nullptr)
			continue;

		const std::size_t total = std::min(GetTotal(responses[i], "tracks"sv),
						   MAX_ITEMS);
		for (std::size_t offset = PAGE_SIZE; offset < total;
		     offset += PAGE_SIZE) {
			more_paths.emplace_back(MakeAlbumPath(albums[i].id, offset));
			more_albums.push_back(i);
		}
	}

	std::vector<nlohmann::json> more;
	if (!more_paths.empty())
		more = Load(more_paths);

	std::vector<QobuzTrack> result;

	const auto add = [&result](const nlohmann::json &page,
				   const nlohmann::json &album){
		if (page.is_null() || GetObject(page, "tracks"sv) == nullptr)
			return;

		for (auto &i : ParseTracks(GetItems(page, "tracks"sv), &album))
			result.emplace_back(std::move(i));
	};

	for (std::size_t i = 0, m = 0; i < responses.size(); ++i) {
		add(responses[i], responses[i]);

		for (; m < more.size() && more_albums[m] == i; ++m)
			add(more[m], responses[i]);
	}

	return result;
}

std::vector<QobuzTrack>
QobuzCatalog::GetPlaylistTracks(std::string_view playlist_id)
{
	CheckId(playlist_id);

	return ParseTracks(LoadItems(fmt::format("playlist/get?playlist_id={}&extra=tracks"sv,
						 playlist_id),
				     "tracks"sv, PAGE_SIZE, MAX_ITEMS));
}

/**
 * The id of an entry of a playlist is a number, but numbers in other
 * objects of this API have become strings before.
 */
static std::string
GetEntryId(const nlohmann::json &j)
{
	const auto i = j.find("playlist_track_id"sv);
	if (i == j.end())
		return {};

	if (i->is_string())
		return i->get<std::string>();

	if (i->is_number_integer())
		return std::to_string(i->get<std::int64_t>());

	return {};
}

static std::vector<QobuzPlaylistEntry>
ParseEntries(std::span<const nlohmann::json> items)
{
	std::vector<QobuzPlaylistEntry> result;
	result.reserve(items.size());

	for (const auto &i : items) {
		QobuzPlaylistEntry entry{GetEntryId(i), GetId(i), false};
		if (!IsQobuzId(entry.id))
			/* without this, the entry cannot be referred
			   to, and all positions would be wrong */
			throw std::runtime_error{"Malformed playlist from Qobuz"};

		/* exactly the tracks which ParseTracks() keeps */
		if (IsStreamable(i)) {
			try {
				ParseTrack(i);
				entry.visible = true;
			} catch (...) {
			}
		}

		result.emplace_back(std::move(entry));
	}

	return result;
}

std::vector<QobuzPlaylistEntry>
ParseQobuzPlaylistEntries(const nlohmann::json &response)
{
	return ParseEntries(GetItems(response, "tracks"sv));
}

std::vector<QobuzPlaylistEntry>
QobuzCatalog::GetPlaylistEntries(std::string_view playlist_id)
{
	CheckId(playlist_id);

	/* the same request as in GetPlaylistTracks(), which is in the
	   cache if a client has just looked at the playlist */
	return ParseEntries(LoadItems(fmt::format("playlist/get?playlist_id={}&extra=tracks"sv,
						  playlist_id),
				      "tracks"sv, PAGE_SIZE, MAX_ITEMS));
}

QobuzTrack
QobuzCatalog::GetTrack(std::string_view track_id)
{
	CheckId(track_id);

	return ParseTrack(Load(fmt::format("track/get?track_id={}"sv, track_id)));
}

static std::string
MakeSearchPath(std::string_view method, std::string_view text,
	       std::size_t limit)
{
	return fmt::format("{}?query={}&limit={}&offset=0"sv,
			   method, CurlEscapeUriPath(text), limit);
}

std::vector<QobuzTrack>
QobuzCatalog::SearchTracks(std::string_view text)
{
	return ParseTracks(GetItems(Load(MakeSearchPath("track/search"sv, text,
							SEARCH_TRACKS)),
				    "tracks"sv));
}

std::vector<QobuzAlbum>
QobuzCatalog::SearchAlbums(std::string_view text)
{
	return ParseAlbums(GetItems(Load(MakeSearchPath("album/search"sv, text,
							SEARCH_ALBUMS)),
				    "albums"sv));
}

std::vector<QobuzArtist>
QobuzCatalog::SearchArtists(std::string_view text)
{
	return ParseArtists(GetItems(Load(MakeSearchPath("artist/search"sv, text,
							 SEARCH_ARTISTS)),
				     "artists"sv));
}

QobuzInfo
QobuzCatalog::GetInfo(QobuzInfoType type, std::string_view id)
{
	CheckId(id);

	switch (type) {
	case QobuzInfoType::ALBUM:
		/* the same request as GetAlbumTracks(), because its
		   response is probably in the cache */
		return ParseQobuzAlbumInfo(Load(MakeAlbumPath(id)));

	case QobuzInfoType::ARTIST:
		{
			const std::array paths{
				fmt::format("artist/get?artist_id={}"sv, id),
				fmt::format("artist/getSimilarArtists?artist_id={}&limit={}&offset=0"sv,
					    id, SIMILAR_ARTISTS),
			};

			const auto responses = Load(paths);
			if (responses.front().is_null())
				throw std::runtime_error{"Failed to load the artist from Qobuz"};

			return ParseQobuzArtistInfo(responses.front(),
						    responses.back());
		}

	case QobuzInfoType::TRACK:
		/* the same request as GetCover() */
		return ParseQobuzTrackInfo(Load(fmt::format("track/get?track_id={}"sv, id)));
	}

	return {};
}

std::string_view
QobuzCatalog::LoadImage(const std::string &url)
{
	const auto now = std::chrono::steady_clock::now();

	const auto *item = image_cache->Find(url, now);
	if (item == nullptr) {
		if (ScopeAllowPending::IsAllowed())
			throw OperationPending{
				std::make_shared<QobuzPendingFetch>(event_loop, GetClient(),
								    image_cache,
								    std::vector{url}),
			};

		auto responses = QobuzFetch(GetClient(), {&url, 1},
					    QOBUZ_FETCH_TIMEOUT);
		image_cache->Put(url, std::move(responses.front()), now);
		item = image_cache->Find(url, now);
		assert(item != nullptr);
	}

	if (item->error)
		std::rethrow_exception(item->error);

	return item->body;
}

std::string_view
QobuzCatalog::GetCover(std::string_view track_id)
{
	CheckId(track_id);

	const auto j = Load(fmt::format("track/get?track_id={}"sv, track_id));

	const auto *album = GetObject(j, "album"sv);
	if (album == nullptr)
		return {};

	const auto *image = GetObject(*album, "image"sv);
	if (image == nullptr)
		return {};

	const std::string large{GetString(*image, "large"sv)};
	if (!IsQobuzImageUrl(large))
		return {};

	/* the API does not mention the largest size, but all covers
	   seem to have it */
	if (constexpr auto suffix = "_600.jpg"sv; large.ends_with(suffix)) {
		const auto max = fmt::format("{}_max.jpg"sv,
					     std::string_view{large}.substr(0, large.size() - suffix.size()));

		try {
			return LoadImage(max);
		} catch (const OperationPending &) {
			throw;
		} catch (...) {
		}
	}

	return LoadImage(large);
}
