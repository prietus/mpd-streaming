// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#include "Catalog.hxx"
#include "Cache.hxx"
#include "Limits.hxx"
#include "PendingFetch.hxx"
#include "Query.hxx"
#include "event/PendingOperation.hxx"
#include "input/plugins/TidalClient.hxx"
#include "input/plugins/TidalError.hxx"
#include "input/plugins/TidalFetch.hxx"
#include "input/plugins/TidalInputPlugin.hxx"
#include "input/plugins/TidalTrack.hxx"
#include "lib/curl/Form.hxx"
#include "util/ByteSizes.hxx"
#include "util/CharUtil.hxx"
#include "util/Domain.hxx"
#include "util/Exception.hxx"
#include "util/StringSplit.hxx"
#include "Log.hxx"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cassert>
#include <stdexcept>

using std::string_view_literals::operator""sv;

static constexpr Domain tidal_db_domain("tidal_db");

/**
 * The server does not allow larger pages for lists of playlists.
 */
static constexpr std::size_t PLAYLISTS_PAGE_SIZE = 50;

/**
 * "Various Artists" has many thousands of albums.
 */
static constexpr std::size_t MAX_ARTIST_ALBUMS = 500;

static constexpr std::size_t MAX_CACHE_SIZE = 64_MiB;
static constexpr std::size_t MAX_IMAGE_CACHE_SIZE = 32_MiB;

static TidalClient &
GetClient()
{
	auto *client = GetTidalClient();
	if (client == nullptr)
		throw std::runtime_error{"The Tidal input plugin is not configured"};

	return *client;
}

[[gnu::pure]]
static std::string_view
GetString(const nlohmann::json &j, std::string_view name) noexcept
{
	const auto i = j.find(name);
	return i != j.end() && i->is_string()
		? i->get<std::string_view>()
		: std::string_view{};
}

static std::string
GetId(const nlohmann::json &j)
{
	return fmt::format_int{j.at("id"sv).get<uint_least64_t>()}.str();
}

[[gnu::pure]]
static bool
IsStreamable(const nlohmann::json &j) noexcept
{
	for (const auto name : {"streamReady"sv, "allowStreaming"sv})
		if (const auto i = j.find(name);
		    i != j.end() && i->is_boolean() && !i->get<bool>())
			return false;

	return true;
}

static TidalArtist
ParseArtist(const nlohmann::json &j)
{
	return {GetId(j), std::string{GetString(j, "name"sv)}};
}

static TidalAlbum
ParseAlbum(const nlohmann::json &j)
{
	TidalAlbum album;
	album.id = GetId(j);
	album.title = GetString(j, "title"sv);
	album.date = GetString(j, "releaseDate"sv);

	if (const auto i = j.find("artist"sv); i != j.end() && i->is_object())
		album.artist = ParseArtist(*i);
	else if (const auto a = j.find("artists"sv);
		 a != j.end() && a->is_array() && !a->empty())
		album.artist = ParseArtist(a->front());

	if (const auto i = j.find("mediaMetadata"sv); i != j.end() && i->is_object())
		if (const auto t = i->find("tags"sv); t != i->end() && t->is_array())
			for (const auto &tag : *t)
				if (tag == "HIRES_LOSSLESS")
					album.hires = true;

	return album;
}

static TidalTrack
ParseTrack(const nlohmann::json &j, const TidalAlbum *album=nullptr)
{
	const auto id = GetId(j);

	auto tag = album != nullptr
		? ParseTidalTrack(j, album->artist.name, album->date)
		: ParseTidalTrack(j);

	/* when this track gets added to the queue, its tags are
	   already known */
	auto &tag_cache = GetClient().GetTagCache();
	tag_cache.Put(id, tag);

	if (const auto i = j.find("album"sv); i != j.end() && i->is_object())
		tag_cache.PutCover(id, GetString(*i, "cover"sv));

	return {fmt::format("tidal://track/{}"sv, id), std::move(tag)};
}

/**
 * Items in the user's collection are wrapped in another object.
 */
static const nlohmann::json &
Unwrap(const nlohmann::json &j, std::string_view name) noexcept
{
	const auto i = j.find(name);
	return i != j.end() && i->is_object() ? *i : j;
}

/**
 * Convert a list of JSON objects, skipping malformed ones.
 */
template<typename F>
static auto
ParseItems(std::span<const nlohmann::json> items, F &&f)
{
	std::vector<decltype(f(items.front()))> result;
	result.reserve(items.size());

	for (const auto &i : items) {
		try {
			result.emplace_back(f(i));
		} catch (const nlohmann::json::exception &) {
			LogError(std::current_exception(),
				 "Malformed item from Tidal");
		}
	}

	return result;
}

static std::vector<TidalAlbum>
ParseAlbums(std::span<const nlohmann::json> items)
{
	return ParseItems(items, [](const auto &i){
		return ParseAlbum(Unwrap(i, "item"sv));
	});
}

static std::vector<TidalArtist>
ParseArtists(std::span<const nlohmann::json> items)
{
	return ParseItems(items, [](const auto &i){
		return ParseArtist(Unwrap(i, "item"sv));
	});
}

/**
 * Shall this item be shown?  Playlists and mixes may contain videos.
 *
 * @param wrapper the object which contains the item
 */
[[gnu::pure]]
static bool
IsVisibleTrack(const nlohmann::json &wrapper, const nlohmann::json &j) noexcept
{
	return IsStreamable(j) && GetString(wrapper, "type"sv) != "video"sv;
}

static std::vector<TidalTrack>
ParseTracks(std::span<const nlohmann::json> items,
	    const TidalAlbum *album=nullptr)
{
	std::vector<nlohmann::json> streamable;
	for (const auto &i : items)
		if (const auto &j = Unwrap(i, "item"sv);
		    IsVisibleTrack(i, j))
			streamable.push_back(j);

	return ParseItems(streamable, [album](const auto &i){
		return ParseTrack(i, album);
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
	if (j.is_array())
		/* some lists (e.g. the credits of a track) come
		   without the object around them */
		j = nlohmann::json::object_t{{"items", std::move(j)}};

	if (!j.is_object())
		throw std::runtime_error{"Malformed response from Tidal"};

	if (const auto i = j.find("items"sv); i != j.end() && !i->is_array())
		throw std::runtime_error{"Malformed response from Tidal"};

	return j;
}

/**
 * Determine the total number of items in a list which may be larger
 * than this page.
 */
[[gnu::pure]]
static std::size_t
GetTotal(const nlohmann::json &j) noexcept
{
	const auto i = j.find("totalNumberOfItems"sv);
	return i != j.end() && i->is_number_unsigned()
		? i->get<std::size_t>()
		: 0;
}

static std::span<const nlohmann::json>
GetItems(const nlohmann::json &j)
{
	return j.at("items"sv).get_ref<const nlohmann::json::array_t &>();
}

TidalCatalog::TidalCatalog(EventLoop &_event_loop) noexcept
	:event_loop(_event_loop),
	 cache(std::make_shared<TidalResponseCache>(MAX_CACHE_SIZE)),
	 image_cache(std::make_shared<TidalResponseCache>(MAX_IMAGE_CACHE_SIZE))
{
}

TidalCatalog::~TidalCatalog() noexcept = default;

void
TidalCatalog::Clear() noexcept
{
	cache->Clear();
}

std::vector<nlohmann::json>
TidalCatalog::Load(std::span<const std::string> paths)
{
	const auto now = std::chrono::steady_clock::now();

	std::vector<std::string> missing;
	for (const auto &i : paths)
		if (cache->Find(i, now) == nullptr)
			missing.push_back(i);

	if (!missing.empty() && ScopeAllowPending::IsAllowed())
		throw OperationPending{
			std::make_shared<TidalPendingFetch>(event_loop, GetClient(),
							    cache, std::move(missing)),
		};

	std::vector<TidalFetchResult> responses;
	if (!missing.empty())
		responses = TidalFetch(GetClient(), missing, TIDAL_FETCH_TIMEOUT);

	std::vector<nlohmann::json> result(paths.size());
	std::exception_ptr error;
	std::size_t n_errors = 0;

	for (std::size_t i = 0, m = 0; i < paths.size(); ++i) {
		const bool is_missing = m < missing.size() &&
			paths[i] == missing[m];

		try {
			if (is_missing) {
				const auto &response = responses[m];
				if (response.error)
					std::rethrow_exception(response.error);

				result[i] = ParseResponse(response.json);
			} else {
				const auto *item = cache->Find(paths[i], now);
				assert(item != nullptr);

				if (item->error)
					std::rethrow_exception(item->error);

				result[i] = ParseResponse(item->body);
			}
		} catch (...) {
			error = std::current_exception();
			++n_errors;
		}

		if (is_missing)
			++m;
	}

	/* this must be done last, because it may evict other items
	   from the cache */
	for (std::size_t i = 0; i < missing.size(); ++i)
		cache->Put(missing[i], std::move(responses[i]), now);

	if (n_errors > 0 && n_errors == paths.size())
		std::rethrow_exception(error);

	if (n_errors > 0 &&
	    /* log this only once, not each time a suspended command
	       is repeated */
	    !ScopeAllowPending::IsAllowed())
		FmtWarning(tidal_db_domain, "{} of {} requests have failed: {}",
			   n_errors, paths.size(),
			   GetFullMessage(error));

	return result;
}

nlohmann::json
TidalCatalog::Load(std::string path)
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
TidalCatalog::LoadItems(std::string_view path, std::size_t max_items,
			std::size_t page_size)
{
	const auto make_path = [path, page_size](std::size_t offset){
		return MakePagePath(path, page_size, offset);
	};

	const auto first = Load(make_path(0));
	const auto first_items = GetItems(first);
	std::vector<nlohmann::json> result{first_items.begin(), first_items.end()};

	const std::size_t total = std::min(GetTotal(first), max_items);

	std::vector<std::string> paths;
	for (std::size_t offset = page_size; offset < total; offset += page_size)
		paths.emplace_back(make_path(offset));

	if (!paths.empty())
		for (const auto &page : Load(paths))
			if (!page.is_null())
				for (const auto &i : GetItems(page))
					result.push_back(i);

	return result;
}

std::string
TidalCatalog::GetUserPath(std::string_view suffix)
{
	const auto session = Load("/sessions");
	return fmt::format("/users/{}{}"sv,
			   session.at("userId"sv).get<uint_least64_t>(), suffix);
}

std::vector<TidalAlbum>
TidalCatalog::GetFavoriteAlbums()
{
	return ParseAlbums(LoadItems(GetUserPath("/favorites/albums"sv)));
}

std::vector<TidalArtist>
TidalCatalog::GetFavoriteArtists()
{
	return ParseArtists(LoadItems(GetUserPath("/favorites/artists"sv)));
}

std::vector<TidalPlaylist>
TidalCatalog::GetPlaylists()
{
	return ParseItems(LoadItems(GetUserPath("/playlistsAndFavoritePlaylists"sv),
				    MAX_ITEMS, PLAYLISTS_PAGE_SIZE),
			  [](const auto &i){
		const auto &j = Unwrap(i, "playlist"sv);
		return TidalPlaylist{
			j.at("uuid"sv).template get<std::string>(),
			std::string{GetString(j, "title"sv)},
			GetString(i, "type"sv) == "USER_CREATED"sv,
		};
	});
}

std::vector<TidalTrack>
TidalCatalog::GetFavoriteTracks()
{
	return ParseTracks(LoadItems(GetUserPath("/favorites/tracks"sv)));
}

std::vector<TidalAlbum>
TidalCatalog::GetArtistAlbums(std::string_view artist_id)
{
	return ParseAlbums(LoadItems(fmt::format("/artists/{}/albums"sv, artist_id),
				     MAX_ARTIST_ALBUMS));
}

std::vector<TidalAlbum>
TidalCatalog::GetArtistSingles(std::string_view artist_id)
{
	return ParseAlbums(LoadItems(fmt::format("/artists/{}/albums?filter=EPSANDSINGLES"sv,
						 artist_id),
				     MAX_ARTIST_ALBUMS));
}

std::vector<TidalTrack>
TidalCatalog::GetArtistTopTracks(std::string_view artist_id)
{
	const auto j = Load(fmt::format("/artists/{}/toptracks?limit=50"sv, artist_id));
	return ParseTracks(GetItems(j));
}

std::vector<TidalTrack>
TidalCatalog::GetArtistRadio(std::string_view artist_id)
{
	const auto j = Load(fmt::format("/artists/{}/radio?limit=100"sv, artist_id));
	return ParseTracks(GetItems(j));
}

std::vector<TidalArtist>
TidalCatalog::GetSimilarArtists(std::string_view artist_id)
{
	const auto j = Load(fmt::format("/artists/{}/similar?limit=50"sv, artist_id));
	return ParseArtists(GetItems(j));
}

std::vector<TidalTrack>
TidalCatalog::GetTrackRadio(std::string_view track_id)
{
	const auto j = Load(fmt::format("/tracks/{}/radio?limit=100"sv, track_id));
	return ParseTracks(GetItems(j));
}

/**
 * Pages are localized; this must be specified.
 */
static constexpr auto PAGE_PARAMETERS = "deviceType=BROWSER&locale=en_US"sv;

static constexpr auto HOME_PARAMETERS = "deviceType=BROWSER&locale=en_US&platform=WEB"sv;

/**
 * The "limit" is the number of lists.
 */
static constexpr auto HOME_PATH = "/v2/home/feed/static?deviceType=BROWSER&locale=en_US&platform=WEB&limit=50"sv;

static constexpr auto LEGACY_HOME_PATH = "/pages/home?deviceType=BROWSER&locale=en_US"sv;

/**
 * The number of items to load from a list on the "home" page.
 */
static constexpr std::size_t HOME_LIST_SIZE = 100;

/**
 * The number of favorite mixes per request, and the maximum number
 * of requests.
 */
static constexpr std::size_t FAVORITE_MIXES_PAGE_SIZE = 50;
static constexpr std::size_t MAX_FAVORITE_MIXES_PAGES = 10;

/**
 * Do not load more than this number of items of a list on a page.
 */
static constexpr std::size_t MAX_PAGE_ITEMS = 300;

/**
 * Tidal does not allow larger pages here.
 */
static constexpr std::size_t PAGE_DATA_PAGE_SIZE = 50;

/**
 * API paths come from the server and are inserted into URLs,
 * therefore be strict.
 */
bool
IsValidTidalPagePath(std::string_view path) noexcept
{
	return path.starts_with("pages/"sv) && path.size() > 6 &&
		path.find("//"sv) == path.npos &&
		std::all_of(path.begin(), path.end(), [](char ch){
			return IsAlphaNumericASCII(ch) || ch == '-' ||
				ch == '_' || ch == '/';
		});
}

/**
 * Is this the path (with an optional query) of a complete list of
 * the "home" page which can be inserted into a URL?
 */
[[gnu::pure]]
static bool
IsValidViewAllPath(std::string_view s) noexcept
{
	const auto [path, query] = Split(s, '?');

	return path.starts_with("home/pages/"sv) &&
		path.find("//"sv) == path.npos &&
		std::all_of(path.begin(), path.end(), [](char ch){
			return IsAlphaNumericASCII(ch) || ch == '-' ||
				ch == '_' || ch == '/';
		}) &&
		std::all_of(query.begin(), query.end(), [](char ch){
			return IsAlphaNumericASCII(ch) || ch == '-' ||
				ch == '_' || ch == '.' || ch == '%' ||
				ch == '=' || ch == '&';
		});
}

/**
 * The title of a mix: there are two formats.
 */
[[gnu::pure]]
static std::string_view
GetMixTitle(const nlohmann::json &j) noexcept
{
	if (const auto title = GetString(j, "title"sv); !title.empty())
		return title;

	const auto i = j.find("titleTextInfo"sv);
	return i != j.end() && i->is_object()
		? GetString(*i, "text"sv)
		: std::string_view{};
}

/**
 * MPD can't play videos.
 */
[[gnu::pure]]
static bool
IsVideoMix(const nlohmann::json &j) noexcept
{
	return GetString(j, "mixType"sv).starts_with("VIDEO"sv) ||
		GetString(j, "type"sv).starts_with("VIDEO"sv);
}

/**
 * Append items which tell their kind to the module.
 *
 * @param key the name of the object inside each item
 */
static void
ParseTypedItems(TidalPageModule &module,
		std::span<const nlohmann::json> items, std::string_view key)
{
	using Type = TidalPageModule::Type;

	for (const auto &i : items) {
		if (!i.is_object())
			continue;

		const auto d = i.find(key);
		if (d == i.end() || !d->is_object())
			continue;

		const auto type = GetString(i, "type"sv);

		try {
			if (type == "ALBUM"sv) {
				module.albums.emplace_back(ParseAlbum(*d));
				module.order.push_back({Type::ALBUMS, module.albums.size() - 1});
			} else if (type == "ARTIST"sv) {
				module.artists.emplace_back(ParseArtist(*d));
				module.order.push_back({Type::ARTISTS, module.artists.size() - 1});
			} else if (type == "PLAYLIST"sv) {
				module.playlists.push_back({
					d->at("uuid"sv).get<std::string>(),
					std::string{GetString(*d, "title"sv)},
				});
				module.order.push_back({Type::PLAYLISTS, module.playlists.size() - 1});
			} else if (type == "MIX"sv) {
				if (IsVideoMix(*d))
					continue;

				module.mixes.push_back({
					d->at("id"sv).get<std::string>(),
					std::string{GetMixTitle(*d)},
				});
				module.order.push_back({Type::MIXES, module.mixes.size() - 1});
			} else if (type == "TRACK"sv) {
				if (IsStreamable(*d))
					module.tracks.emplace_back(ParseTrack(*d));
			}

			/* everything else (e.g. videos, links to web
			   pages) is of no use */
		} catch (const nlohmann::json::exception &) {
			LogError(std::current_exception(),
				 "Malformed item from Tidal");
		}
	}
}

/**
 * If all items of a #MIXED module are of the same kind, then convert
 * it to a module of that kind.
 */
static void
Simplify(TidalPageModule &module) noexcept
{
	using Type = TidalPageModule::Type;

	if (module.type != Type::MIXED)
		return;

	const unsigned n = !module.albums.empty() + !module.artists.empty() +
		!module.playlists.empty() + !module.mixes.empty() +
		!module.tracks.empty();
	if (n != 1)
		return;

	if (!module.albums.empty())
		module.type = Type::ALBUMS;
	else if (!module.artists.empty())
		module.type = Type::ARTISTS;
	else if (!module.playlists.empty())
		module.type = Type::PLAYLISTS;
	else if (!module.tracks.empty())
		module.type = Type::TRACKS;
	else {
		module.type = Type::MIXES;
		module.playlists = std::move(module.mixes);
		module.mixes.clear();
	}

	module.order.clear();
}

static bool
ParsePageModuleType(std::string_view s, TidalPageModule::Type &type) noexcept
{
	using Type = TidalPageModule::Type;

	if (s == "ALBUM_LIST"sv)
		type = Type::ALBUMS;
	else if (s == "ARTIST_LIST"sv)
		type = Type::ARTISTS;
	else if (s == "PLAYLIST_LIST"sv)
		type = Type::PLAYLISTS;
	else if (s == "MIX_LIST"sv)
		type = Type::MIXES;
	else if (s == "TRACK_LIST"sv)
		type = Type::TRACKS;
	else if (s == "PAGE_LINKS"sv || s == "PAGE_LINKS_CLOUD"sv)
		type = Type::LINKS;
	else if (s == "MIXED_TYPES_LIST"sv)
		type = Type::MIXED;
	else
		/* e.g. videos, articles, promotions */
		return false;

	return true;
}

/**
 * Append the items of a list on a page to the module.
 */
static void
ParsePageItems(TidalPageModule &module, std::span<const nlohmann::json> items)
{
	using Type = TidalPageModule::Type;

	const auto append = [](auto &dest, auto &&src){
		for (auto &i : src)
			dest.emplace_back(std::move(i));
	};

	switch (module.type) {
	case Type::ALBUMS:
		append(module.albums, ParseAlbums(items));
		break;

	case Type::ARTISTS:
		append(module.artists, ParseArtists(items));
		break;

	case Type::PLAYLISTS:
		append(module.playlists, ParseItems(items, [](const auto &i){
			return TidalPlaylist{
				i.at("uuid"sv).template get<std::string>(),
				std::string{GetString(i, "title"sv)},
			};
		}));
		break;

	case Type::MIXES:
		for (const auto &i : items) {
			if (!i.is_object() || IsVideoMix(i))
				continue;

			if (const auto id = GetString(i, "id"sv); !id.empty())
				module.playlists.push_back({
					std::string{id},
					std::string{GetMixTitle(i)},
				});
		}
		break;

	case Type::TRACKS:
		append(module.tracks, ParseTracks(items));
		break;

	case Type::LINKS:
		for (const auto &i : items) {
			if (!i.is_object())
				continue;

			const auto path = GetString(i, "apiPath"sv);
			if (IsValidTidalPagePath(path) &&
			    /* MPD can't play videos */
			    path != "pages/videos"sv)
				module.playlists.push_back({
					std::string{path},
					std::string{GetString(i, "title"sv)},
				});
		}
		break;

	case Type::MIXED:
		ParseTypedItems(module, items, "item"sv);
		break;
	}
}

[[gnu::pure]]
static bool
IsEmpty(const TidalPageModule &module) noexcept
{
	return module.albums.empty() && module.artists.empty() &&
		module.playlists.empty() && module.tracks.empty() &&
		module.mixes.empty();
}

static void
ClearItems(TidalPageModule &module) noexcept
{
	module.albums.clear();
	module.artists.clear();
	module.playlists.clear();
	module.tracks.clear();
	module.mixes.clear();
	module.order.clear();
}

TidalPage
TidalCatalog::GetPage(std::string_view api_path)
{
	if (!IsValidTidalPagePath(api_path))
		throw std::invalid_argument{"Malformed page path"};

	return ParseTidalPage(Load(fmt::format("/{}?{}"sv, api_path, PAGE_PARAMETERS)));
}

TidalPage
ParseTidalPage(const nlohmann::json &j)
{
	TidalPage page;

	for (const auto &row : j.at("rows"sv)) {
		if (!row.is_object())
			continue;

		const auto modules = row.find("modules"sv);
		if (modules == row.end() || !modules->is_array())
			continue;

		for (const auto &m : *modules) {
			TidalPageModule module;
			if (!m.is_object() ||
			    !ParsePageModuleType(GetString(m, "type"sv), module.type))
				continue;

			const auto list = m.find("pagedList"sv);
			if (list == m.end() || !list->is_object())
				continue;

			if (const auto i = list->find("items"sv);
			    i == list->end() || !i->is_array())
				continue;

			module.title = GetString(m, "title"sv);
			module.typed = module.type == TidalPageModule::Type::MIXED;

			const auto items = GetItems(*list);
			ParsePageItems(module, items);
			Simplify(module);

			if (const auto data_path = GetString(*list, "dataApiPath"sv);
			    IsValidTidalPagePath(data_path)) {
				module.data_paths.emplace_back(data_path);
				module.incomplete = GetTotal(*list) > items.size();
			}

			if (IsEmpty(module))
				continue;

			/* e.g. two rows of "Custom mixes" */
			const auto same = module.typed
				? page.modules.end()
				: std::find_if(page.modules.begin(), page.modules.end(), [&module](const auto &i){
					return !i.typed && i.type == module.type &&
						i.title == module.title;
				});

			if (same == page.modules.end()) {
				page.modules.emplace_back(std::move(module));
				continue;
			}

			for (auto &i : module.albums)
				same->albums.emplace_back(std::move(i));
			for (auto &i : module.artists)
				same->artists.emplace_back(std::move(i));
			for (auto &i : module.playlists)
				same->playlists.emplace_back(std::move(i));
			for (auto &i : module.tracks)
				same->tracks.emplace_back(std::move(i));
			for (auto &i : module.data_paths)
				same->data_paths.emplace_back(std::move(i));
			same->incomplete = same->incomplete || module.incomplete;
		}
	}

	return page;
}

TidalPage
ParseTidalHome(const nlohmann::json &j)
{
	using Type = TidalPageModule::Type;

	TidalPage page;

	for (const auto &m : j.at("items"sv)) {
		if (!m.is_object())
			continue;

		const auto items = m.find("items"sv);
		if (items == m.end() || !items->is_array())
			continue;

		TidalPageModule module;
		module.type = Type::MIXED;
		module.typed = true;
		module.title = GetString(m, "title"sv);

		ParseTypedItems(module,
				items->get_ref<const nlohmann::json::array_t &>(),
				"data"sv);
		if (IsEmpty(module))
			continue;

		Simplify(module);

		if (const auto view_all = GetString(m, "viewAll"sv);
		    IsValidViewAllPath(view_all)) {
			module.view_all = view_all;
			module.incomplete = true;
		}

		page.modules.emplace_back(std::move(module));
	}

	return page;
}

TidalPage
TidalCatalog::GetHome()
{
	const std::array paths{
		std::string{HOME_PATH},
		std::string{LEGACY_HOME_PATH},
	};

	/* if one of them fails, it is null */
	const auto responses = Load(paths);

	if (const auto &j = responses[0]; !j.is_null()) {
		try {
			return ParseTidalHome(j);
		} catch (const nlohmann::json::exception &) {
			if (responses[1].is_null())
				throw;
		}
	}

	return ParseTidalPage(responses[1]);
}

void
TidalCatalog::CompletePageModule(TidalPageModule &module)
{
	using Type = TidalPageModule::Type;

	if (!module.incomplete)
		return;

	if (!module.view_all.empty()) {
		/* a list of the "home" page; if this fails, there's
		   still the beginning of the list */
		TidalPageModule complete;
		complete.type = Type::MIXED;

		try {
			const auto j = Load(fmt::format("/v2/{}{}{}&limit={}"sv,
							module.view_all,
							module.view_all.find('?') == module.view_all.npos ? '?' : '&',
							HOME_PARAMETERS, HOME_LIST_SIZE));
			ParseTypedItems(complete, GetItems(j), "data"sv);
		} catch (const OperationPending &) {
			throw;
		} catch (...) {
			if (!ScopeAllowPending::IsAllowed())
				LogError(std::current_exception(),
					 "Failed to load a list from Tidal");
		}

		if (!IsEmpty(complete)) {
			Simplify(complete);

			ClearItems(module);
			module.type = complete.type;
			module.albums = std::move(complete.albums);
			module.artists = std::move(complete.artists);
			module.playlists = std::move(complete.playlists);
			module.tracks = std::move(complete.tracks);
			module.mixes = std::move(complete.mixes);
			module.order = std::move(complete.order);
		}

		module.incomplete = false;
		return;
	}

	/* load everything before modifying the module, because this
	   may throw OperationPending */
	std::vector<std::vector<nlohmann::json>> lists;
	lists.reserve(module.data_paths.size());
	for (const auto &i : module.data_paths)
		lists.emplace_back(LoadItems(fmt::format("/{}?{}"sv, i, PAGE_PARAMETERS),
					     MAX_PAGE_ITEMS, PAGE_DATA_PAGE_SIZE));

	ClearItems(module);

	if (module.typed)
		module.type = Type::MIXED;

	for (const auto &i : lists)
		ParsePageItems(module, i);

	Simplify(module);

	module.incomplete = false;
}

std::vector<TidalPlaylist>
ParseTidalFavoriteMixes(const nlohmann::json &j, std::string &cursor)
{
	std::vector<TidalPlaylist> result;

	for (const auto &i : j.at("items"sv)) {
		if (!i.is_object())
			continue;

		const auto &m = Unwrap(i, "data"sv);
		if (IsVideoMix(m))
			continue;

		if (const auto id = GetString(m, "id"sv); !id.empty())
			result.push_back({
				std::string{id},
				std::string{GetMixTitle(m)},
			});
	}

	cursor = GetString(j, "cursor"sv);
	return result;
}

std::vector<TidalPlaylist>
TidalCatalog::GetFavoriteMixes()
{
	std::vector<TidalPlaylist> result;
	std::string cursor;

	for (std::size_t n = 0; n < MAX_FAVORITE_MIXES_PAGES; ++n) {
		auto path = fmt::format("/v2/favorites/mixes?limit={}&offset=0"sv,
					FAVORITE_MIXES_PAGE_SIZE);
		if (!cursor.empty())
			path += fmt::format("&cursor={}"sv, cursor);

		for (auto &i : ParseTidalFavoriteMixes(Load(std::move(path)), cursor))
			result.emplace_back(std::move(i));

		if (cursor.empty() ||
		    /* it is inserted into a URL */
		    !std::all_of(cursor.begin(), cursor.end(), [](char ch){
			    return IsAlphaNumericASCII(ch) || ch == '-' || ch == '_';
		    }))
			break;
	}

	return result;
}

static constexpr auto FEED_PATH = "/v2/feed/activities?limit=100&locale=en_US&deviceType=BROWSER"sv;

/**
 * Collect all objects with the given name from the "feed".
 */
static std::vector<nlohmann::json>
GetFeedItems(const nlohmann::json &j, std::string_view name)
{
	std::vector<nlohmann::json> items;
	for (const auto &i : j.at("activities"sv))
		if (const auto &a = Unwrap(i, "followableActivity"sv);
		    a.contains(name))
			items.push_back(a.at(name));
	return items;
}

std::vector<TidalPlaylist>
TidalCatalog::GetMixes()
{
	/* the first one is the description of a web page, which
	   consists of rows of modules; only one kind of module is
	   interesting */
	const std::array paths{
		std::string{"/pages/my_collection_my_mixes?deviceType=BROWSER"},
		std::string{FEED_PATH},
	};

	/* if one of them fails, it is null */
	const auto responses = Load(paths);

	std::vector<nlohmann::json> items;
	if (const auto &j = responses[0]; !j.is_null())
		for (const auto &row : j.at("rows"sv))
			for (const auto &module : row.at("modules"sv))
				if (GetString(module, "type"sv) == "MIX_LIST"sv)
					for (const auto &i : GetItems(module.at("pagedList"sv)))
						/* MPD can't play videos */
						if (!GetString(i, "mixType"sv).starts_with("VIDEO"sv))
							items.push_back(i);

	auto result = ParseItems(items, [](const auto &i){
		return TidalPlaylist{
			i.at("id"sv).template get<std::string>(),
			std::string{GetString(i, "title"sv)},
		};
	});

	/* "My Most Listened" of each month */
	if (const auto &j = responses[1]; !j.is_null())
		for (auto &i : ParseItems(GetFeedItems(j, "historyMix"sv), [](const auto &m){
			return TidalPlaylist{
				m.at("id"sv).template get<std::string>(),
				fmt::format("{} - {}"sv,
					    GetString(m, "title"sv),
					    GetString(m, "subTitle"sv)),
			};
		}))
			result.emplace_back(std::move(i));

	return result;
}

std::vector<TidalTrack>
TidalCatalog::GetMixTracks(std::string_view mix_id)
{
	return ParseTracks(LoadItems(fmt::format("/mixes/{}/items"sv, mix_id)));
}

std::vector<TidalAlbum>
TidalCatalog::GetNewReleases()
{
	return ParseAlbums(GetFeedItems(Load(std::string{FEED_PATH}), "album"sv));
}

static std::string
MakePlaylistItemsPath(std::string_view playlist_id)
{
	return fmt::format("/playlists/{}/items"sv, playlist_id);
}

std::vector<TidalTrack>
TidalCatalog::GetPlaylistTracks(std::string_view playlist_id)
{
	return ParseTracks(LoadItems(MakePlaylistItemsPath(playlist_id)));
}

TidalPlaylistContents
TidalCatalog::GetPlaylistContents(std::string_view playlist_id)
{
	const auto path = MakePlaylistItemsPath(playlist_id);
	const auto items = LoadItems(path);

	TidalPlaylistContents result;

	/* modifying the wrong version of a playlist would damage it,
	   therefore check whether all pages are there and whether they
	   belong to the same version */

	const auto now = std::chrono::steady_clock::now();
	std::size_t total = 0;
	for (std::size_t offset = 0; offset == 0 || offset < total; offset += PAGE_SIZE) {
		const auto *page = cache->Find(MakePagePath(path, PAGE_SIZE, offset), now);
		if (page == nullptr || page->error || page->etag.empty())
			throw std::runtime_error{"Failed to load the Tidal playlist"};

		if (offset == 0) {
			total = GetTotal(ParseResponse(page->body));
			result.etag = page->etag;
		} else if (page->etag != result.etag &&
			   /* see TidalPlaylistWrite::OnStep() */
			   !(cache->IsOwnVersion(playlist_id, page->etag) &&
			     cache->IsOwnVersion(playlist_id, result.etag))) {
			cache->Forget(fmt::format("/playlists/{}"sv, playlist_id));
			throw std::runtime_error{"The Tidal playlist was modified meanwhile; please try again"};
		}
	}

	if (items.size() != total)
		throw std::runtime_error{"Failed to load the Tidal playlist"};

	result.items.reserve(items.size());
	for (const auto &i : items) {
		const auto &j = Unwrap(i, "item"sv);
		result.items.push_back({GetId(j), IsVisibleTrack(i, j)});
	}

	return result;
}

std::string
TidalCatalog::GetPlaylistDescription(std::string_view playlist_id)
{
	const auto j = Load(fmt::format("/playlists/{}"sv, playlist_id));
	return std::string{GetString(j, "description"sv)};
}

std::vector<TidalTrack>
TidalCatalog::GetAlbumTracks(std::span<const TidalAlbum> albums)
{
	if (albums.empty())
		return {};

	std::vector<std::string> paths;
	paths.reserve(albums.size());
	for (const auto &i : albums)
		/* must be the same path as in LoadItems() to share
		   the cache */
		paths.emplace_back(fmt::format("/albums/{}/tracks?limit={}&offset=0"sv,
					       i.id, PAGE_SIZE));

	const auto pages = Load(paths);

	std::vector<TidalTrack> result;
	for (std::size_t i = 0; i < albums.size(); ++i) {
		if (pages[i].is_null())
			continue;

		/* only very few albums have more than one page */
		auto tracks = GetTotal(pages[i]) > PAGE_SIZE
			? ParseTracks(LoadItems(fmt::format("/albums/{}/tracks"sv,
							    albums[i].id)),
				      &albums[i])
			: ParseTracks(GetItems(pages[i]), &albums[i]);

		for (auto &track : tracks)
			result.emplace_back(std::move(track));
	}

	return result;
}

TidalAlbum
TidalCatalog::GetAlbum(std::string_view album_id)
{
	return ParseAlbum(Load(fmt::format("/albums/{}"sv, album_id)));
}

static std::string
MakeSearchPath(std::string_view type, std::string_view query, unsigned limit)
{
	return fmt::format("/search/{}?{}&limit={}"sv, type,
			   EncodeForm({{"query", std::string{query}}}), limit);
}

std::vector<TidalArtist>
TidalCatalog::SearchArtists(std::string_view query)
{
	const auto j = Load(MakeSearchPath("artists"sv, query, 20));
	return ParseArtists(GetItems(j));
}

std::vector<TidalAlbum>
TidalCatalog::SearchAlbums(std::string_view query)
{
	const auto j = Load(MakeSearchPath("albums"sv, query, 50));
	return ParseAlbums(GetItems(j));
}

std::vector<TidalTrack>
TidalCatalog::SearchTracks(std::string_view query)
{
	const auto j = Load(MakeSearchPath("tracks"sv, query, 300));
	return ParseTracks(GetItems(j));
}

TidalTrack
TidalCatalog::GetTrack(std::string_view track_id)
{
	if (auto tag = GetClient().GetTagCache().Get(track_id))
		return {fmt::format("tidal://track/{}"sv, track_id), std::move(*tag)};

	return ParseTrack(Load(fmt::format("/tracks/{}"sv, track_id)));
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

std::string
TidalCatalog::GetCoverId(std::string_view track_id)
{
	const auto &tag_cache = GetClient().GetTagCache();
	if (auto id = tag_cache.GetCover(track_id))
		return std::move(*id);

	/* this adds it to the tag_cache */
	ParseTrack(Load(fmt::format("/tracks/{}"sv, track_id)));
	return tag_cache.GetCover(track_id).value_or(std::string{});
}

std::string_view
TidalCatalog::LoadImage(const std::string &path)
{
	const auto now = std::chrono::steady_clock::now();

	const auto *item = image_cache->Find(path, now);
	if (item == nullptr) {
		if (ScopeAllowPending::IsAllowed())
			throw OperationPending{
				std::make_shared<TidalPendingFetch>(event_loop, GetClient(),
								    image_cache,
								    std::vector{path}),
			};

		auto responses = TidalFetch(GetClient(), {&path, 1},
					    TIDAL_FETCH_TIMEOUT);
		image_cache->Put(path, std::move(responses.front()), now);
		item = image_cache->Find(path, now);
		assert(item != nullptr);
	}

	if (item->error)
		std::rethrow_exception(item->error);

	return item->body;
}

std::string_view
TidalCatalog::GetCover(std::string_view track_id)
{
	auto id = GetCoverId(track_id);
	if (!IsValidImageId(id))
		return {};

	std::replace(id.begin(), id.end(), '-', '/');

	try {
		return LoadImage(fmt::format("/images/{}/1280x1280.jpg"sv, id));
	} catch (const TidalError &e) {
		if (e.GetStatus() != 403 && e.GetStatus() != 404)
			throw;
	}

	/* old albums may not be available in the largest size */
	return LoadImage(fmt::format("/images/{}/640x640.jpg"sv, id));
}

TidalInfo
TidalCatalog::GetInfo(TidalInfoType type, std::string_view id)
{
	if (!IsTidalId(id))
		throw std::invalid_argument{"Malformed Tidal id"};

	/* the requests for the item itself are the ones of
	   GetAlbum() and GetTrack(), whose responses are probably in
	   the cache; what else Tidal knows is optional */
	const auto load = [this](std::vector<std::string> paths){
		auto responses = Load(paths);
		if (responses.front().is_null())
			throw std::runtime_error{"Failed to load the item from Tidal"};

		return responses;
	};

	switch (type) {
	case TidalInfoType::ALBUM:
		{
			const auto responses = load({
				fmt::format("/albums/{}"sv, id),
				fmt::format("/albums/{}/review"sv, id),
			});

			return ParseTidalAlbumInfo(responses[0], responses[1]);
		}

	case TidalInfoType::ARTIST:
		{
			const auto responses = load({
				fmt::format("/artists/{}"sv, id),
				fmt::format("/artists/{}/bio"sv, id),
				/* the same request as GetSimilarArtists() */
				fmt::format("/artists/{}/similar?limit=50"sv, id),
			});

			return ParseTidalArtistInfo(responses[0], responses[1],
						    responses[2]);
		}

	case TidalInfoType::TRACK:
		{
			const auto responses = load({
				fmt::format("/tracks/{}"sv, id),
				fmt::format("/tracks/{}/credits"sv, id),
			});

			const auto &credits = responses[1];
			const auto items = credits.is_object()
				? credits.find("items"sv)
				: credits.end();

			return ParseTidalTrackInfo(responses[0],
						   items != credits.end()
						   ? *items
						   : nlohmann::json{});
		}

	case TidalInfoType::LYRICS:
		try {
			return ParseTidalLyrics(Load(fmt::format("/tracks/{}/lyrics"sv, id)));
		} catch (const TidalError &e) {
			if (e.GetStatus() == 404)
				/* Tidal has no lyrics for this track */
				return {};

			throw;
		}
	}

	return {};
}
