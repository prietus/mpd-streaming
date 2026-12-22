// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#include "QobuzDatabasePlugin.hxx"
#include "Catalog.hxx"
#include "Glue.hxx"
#include "Names.hxx"
#include "Playlists.hxx"
#include "Query.hxx"
#include "db/DatabaseError.hxx"
#include "db/DatabaseListener.hxx"
#include "db/DatabasePlugin.hxx"
#include "db/Interface.hxx"
#include "db/LightDirectory.hxx"
#include "db/Selection.hxx"
#include "db/Stats.hxx"
#include "db/UniqueTags.hxx"
#include "db/VHelper.hxx"
#include "event/PendingOperation.hxx"
#include "song/Filter.hxx"
#include "song/LightSong.hxx"
#include "song/StringFilter.hxx"
#include "song/TagSongFilter.hxx"
#include "tag/Builder.hxx"
#include "util/Domain.hxx"
#include "util/RecursiveMap.hxx"
#include "util/ScopeExit.hxx"
#include "util/StringSplit.hxx"
#include "Log.hxx"

#include <fmt/format.h>

#include <optional>
#include <algorithm>
#include <functional>
#include <set>
#include <string>
#include <utility>

using std::string_view_literals::operator""sv;

static constexpr Domain qobuz_db_domain("qobuz_db");

/* the names of the top-level directories */
static constexpr auto ALBUMS = "Albums"sv;
static constexpr auto ARTISTS = "Artists"sv;
static constexpr auto DISCOVER = "Discover"sv;
static constexpr auto PLAYLISTS = "Playlists"sv;
static constexpr auto TRACKS = "Tracks"sv;

/**
 * The directories inside "Discover" which show one of Qobuz's lists
 * of albums, and the names of these lists in the API.
 */
static constexpr std::pair<std::string_view, std::string_view> featured[] = {
	{"Ideal Discography"sv, "ideal-discography"sv},
	{"Most Streamed"sv, "most-streamed"sv},
	{"New Releases"sv, "new-releases-full"sv},
	{"Press Awards"sv, "press-awards"sv},
	{"Qobuzissime"sv, "qobuzissims"sv},
};

/**
 * The directory inside "Discover/Playlists" which contains Qobuz's
 * playlists of all categories; the other ones are the categories.
 */
static constexpr auto ALL = "All"sv;

/**
 * These directories are not listed, because any id can be appended to
 * them.  They are meant to be used by scripts and by clients which
 * know the ids.
 */
static constexpr auto ALBUM = "Album"sv;
static constexpr auto ARTIST = "Artist"sv;
static constexpr auto LABEL = "Label"sv;

/**
 * The special directories inside an artist.
 */
static constexpr std::pair<std::string_view, QobuzReleaseType> artist_directories[] = {
	{"Compilations"sv, QobuzReleaseType::COMPILATION},
	{"Live"sv, QobuzReleaseType::LIVE},
	{"Singles & EPs"sv, QobuzReleaseType::SINGLE},
};

/**
 * Do not load the tracks of more than this number of albums (or
 * playlists) at a time, because each one needs a HTTP request.
 */
static constexpr std::size_t MAX_CONTAINERS = 100;

/**
 * Do not load more than this number of albums found by a search.
 */
static constexpr std::size_t MAX_SEARCH_ALBUMS = 20;

namespace {

/**
 * A #LightSong which owns all of its data.
 */
struct QobuzSongData {
	const QobuzTrack track;

	explicit QobuzSongData(QobuzTrack &&_track) noexcept
		:track(std::move(_track)) {}
};

struct QobuzSong final : QobuzSongData, LightSong {
	explicit QobuzSong(QobuzTrack &&_track) noexcept
		:QobuzSongData(std::move(_track)),
		 LightSong(track.uri.c_str(), track.tag) {}
};

/**
 * Passes songs to a #VisitSong function, but only those which match
 * the filter, and each one only once.
 */
class SongSink {
	const SongFilter *const filter;
	const VisitSong &visit_song;

	std::set<std::string, std::less<>> seen;

public:
	SongSink(const SongFilter *_filter, const VisitSong &_visit_song) noexcept
		:filter(_filter), visit_song(_visit_song) {}

	bool empty() const noexcept {
		return seen.empty();
	}

	void Add(std::span<const QobuzTrack> tracks) {
		for (const auto &i : tracks) {
			const LightSong song{i.uri.c_str(), i.tag};
			if (MatchQobuzSong(filter, song) &&
			    seen.emplace(i.uri).second)
				visit_song(song);
		}
	}

	/**
	 * Like Add(), but keep duplicates, because they are
	 * intentional in a playlist.
	 */
	void AddPlaylist(std::span<const QobuzTrack> tracks) {
		for (const auto &i : tracks) {
			const LightSong song{i.uri.c_str(), i.tag};
			if (MatchQobuzSong(filter, song))
				visit_song(song);
		}
	}
};

class QobuzDatabase;

/**
 * The instance used by the functions in Glue.hxx.
 */
QobuzDatabase *global_qobuz_database;

class QobuzDatabase final : public Database {
	DatabaseListener &listener;

	/**
	 * This is only a cache, therefore it can be modified by
	 * "const" methods.  It is not protected by a mutex because
	 * this plugin sets #FLAG_MAIN_THREAD_ONLY.
	 */
	mutable QobuzCatalog catalog;

	unsigned update_id = 0;

	/**
	 * Is this instance mounted inside another database?  See
	 * CreateMountedQobuzDatabase().
	 */
	const bool mounted;

	/**
	 * The directory of the other database in which this one is
	 * mounted; empty if it is not.
	 */
	const std::string mount_point;

	/**
	 * While Resolve() runs: Walk() stores here what the directory
	 * is.
	 */
	mutable std::optional<QobuzItemId> *resolving = nullptr;

public:
	QobuzDatabase(EventLoop &event_loop, DatabaseListener &_listener,
		      bool _mounted, std::string_view _mount_point={}) noexcept
		:Database(qobuz_db_plugin), listener(_listener),
		 catalog(event_loop),
		 mounted(_mounted), mount_point(_mount_point) {
		if (global_qobuz_database == nullptr)
			global_qobuz_database = this;
	}

	~QobuzDatabase() noexcept override {
		if (global_qobuz_database == this)
			global_qobuz_database = nullptr;
	}

	QobuzCatalog &GetCatalog() const noexcept {
		return catalog;
	}

	static DatabasePtr Create(EventLoop &main_event_loop, EventLoop &,
				  DatabaseListener &listener,
				  const ConfigBlock &) {
		return std::make_unique<QobuzDatabase>(main_event_loop,
						       listener, false);
	}

	/* virtual methods from class Database */
	void Close() noexcept override {
		catalog.Clear();
	}

	const LightSong *GetSong(std::string_view uri) const override;

	void ReturnSong(const LightSong *song) const noexcept override {
		delete static_cast<const QobuzSong *>(song);
	}

	void Visit(const DatabaseSelection &selection,
		   VisitDirectory visit_directory,
		   VisitSong visit_song,
		   VisitPlaylist visit_playlist) const override;

	RecursiveMap<std::string> CollectUniqueTags(const DatabaseSelection &selection,
						    std::span<const TagType> tag_types) const override;

	DatabaseStats GetStats(const DatabaseSelection &) const override {
		/* counting would require loading the whole
		   collection */
		DatabaseStats stats;
		stats.Clear();
		return stats;
	}

	unsigned Update(const char *uri_utf8, bool discard) override;

	std::chrono::system_clock::time_point GetUpdateStamp() const noexcept override {
		return std::chrono::system_clock::time_point::min();
	}

	/**
	 * If #OperationPending is allowed, throw it if DoVisit() needs
	 * data which is not yet available.
	 */
	void Prefetch(const DatabaseSelection &selection,
		      bool want_songs) const;

	/**
	 * Implements ResolveQobuzDirectory().
	 */
	QobuzItemId Resolve(std::string_view uri) const;

private:
	/**
	 * Tell Resolve() what the directory is which Walk() has
	 * found.
	 */
	void Found(QobuzItemId::Type type, std::string_view id) const {
		if (resolving != nullptr)
			resolving->emplace(QobuzItemId{type, std::string{id}});
	}

	void DoVisit(const DatabaseSelection &selection,
		     const VisitDirectory &visit_directory,
		     const VisitSong &visit_song) const;

	RecursiveMap<std::string> DoCollectUniqueTags(const DatabaseSelection &selection,
						      std::span<const TagType> tag_types) const;

	/**
	 * Visit one directory.
	 */
	void Walk(std::string_view uri, bool recursive,
		  const VisitDirectory &visit_directory,
		  SongSink *sink) const;

	void WalkAlbums(std::string_view parent,
			std::span<const QobuzAlbum> albums, bool with_artist,
			std::string_view name, bool recursive,
			const VisitDirectory &visit_directory,
			SongSink *sink) const;

	void WalkArtist(std::string_view path, const QobuzArtist &artist,
			std::string_view rest, bool recursive,
			const VisitDirectory &visit_directory,
			SongSink *sink) const;

	void WalkPlaylists(std::string_view parent,
			   std::span<const QobuzPlaylist> playlists,
			   std::string_view name, bool recursive,
			   const VisitDirectory &visit_directory,
			   SongSink *sink) const;

	/**
	 * Walk Qobuz's own playlists, which are sorted into
	 * categories.
	 *
	 * @param rest the path inside "Discover/Playlists"
	 */
	void WalkFeaturedPlaylists(std::string_view parent,
				   std::string_view rest, bool recursive,
				   const VisitDirectory &visit_directory,
				   SongSink *sink) const;

	void WalkDiscover(std::string_view rest, bool recursive,
			  const VisitDirectory &visit_directory,
			  SongSink *sink) const;

	/**
	 * Visit the user's favorite albums and tracks.
	 */
	void VisitCollection(SongSink &sink) const;

	void Search(const SongFilter &filter, SongSink &sink) const;

	/**
	 * Find an artist, preferring those in the user's collection.
	 */
	std::vector<QobuzArtist> FindArtist(const StringFilter &name) const;

	/**
	 * Returns all albums of the given artist, beginning with
	 * those in the user's collection.
	 */
	std::vector<QobuzAlbum> GetAllAlbums(const QobuzArtist &artist) const;

	/**
	 * Find albums which may match the query.
	 */
	std::vector<QobuzAlbum> FindAlbums(const QobuzQuery &query) const;

	std::vector<QobuzTrack> GetAlbumTracks(std::span<const QobuzAlbum> albums,
					       std::size_t max=MAX_CONTAINERS) const;
};

} // anonymous namespace

[[noreturn]]
static void
ThrowNotFound(const char *msg)
{
	throw DatabaseError(DatabaseErrorCode::NOT_FOUND, msg);
}

static void
EmitDirectory(const VisitDirectory &visit_directory,
	      std::string_view parent, std::string_view name)
{
	if (!visit_directory)
		return;

	const auto uri = parent.empty()
		? std::string{name}
		: fmt::format("{}/{}"sv, parent, name);
	visit_directory(LightDirectory{uri.c_str(), std::chrono::system_clock::time_point::min()});
}

/**
 * Look up an item by its directory name.  Throws if there is none.
 */
template<typename T>
static const T &
FindName(std::span<const T> items, std::span<const std::string> names,
	 std::string_view name)
{
	const auto i = std::find(names.begin(), names.end(), name);
	if (i == names.end())
		ThrowNotFound("No such directory");

	return items[std::distance(names.begin(), i)];
}

template<typename T>
static std::span<const T>
Limit(std::span<const T> items, std::size_t max) noexcept
{
	if (items.size() <= max)
		return items;

	/* log this only once, not each time a suspended command is
	   repeated */
	if (!ScopeAllowPending::IsAllowed())
		FmtWarning(qobuz_db_domain,
			   "Loading only the first {} of {} albums/playlists",
			   max, items.size());

	return items.first(max);
}

std::vector<QobuzTrack>
QobuzDatabase::GetAlbumTracks(std::span<const QobuzAlbum> albums,
			      std::size_t max) const
{
	return catalog.GetAlbumTracks(Limit(albums, max));
}

const LightSong *
QobuzDatabase::GetSong(std::string_view uri) const
{
	const auto id = ParseQobuzTrackUri(uri);
	if (id.empty())
		ThrowNotFound("No such song");

	return new QobuzSong(catalog.GetTrack(id));
}

unsigned
QobuzDatabase::Update(const char *, bool)
{
	/* there is nothing to be updated, but this is a good way for
	   the user to see changes to the collection immediately */
	catalog.Clear();
	listener.OnDatabaseModified();

	if (++update_id == 0)
		++update_id;
	return update_id;
}

void
QobuzDatabase::WalkAlbums(std::string_view parent,
			  std::span<const QobuzAlbum> albums, bool with_artist,
			  std::string_view name, bool recursive,
			  const VisitDirectory &visit_directory,
			  SongSink *sink) const
{
	const auto names = MakeQobuzNames(albums, with_artist);

	if (!name.empty()) {
		const auto &album = FindName(albums, std::span<const std::string>{names}, name);
		Found(QobuzItemId::Type::ALBUM, album.id);
		if (sink != nullptr)
			sink->Add(catalog.GetAlbumTracks({&album, 1}));
		return;
	}

	for (const auto &i : names)
		EmitDirectory(visit_directory, parent, i);

	if (recursive && sink != nullptr)
		sink->Add(GetAlbumTracks(albums));
}

void
QobuzDatabase::WalkArtist(std::string_view path, const QobuzArtist &artist,
			  std::string_view rest, bool recursive,
			  const VisitDirectory &visit_directory,
			  SongSink *sink) const
{
	if (resolving != nullptr && rest.empty()) {
		/* the albums are not needed */
		Found(QobuzItemId::Type::ARTIST, artist.id);
		return;
	}

	const auto [first, name] = Split(rest, '/');

	for (const auto &[directory, type] : artist_directories) {
		if (first == directory) {
			WalkAlbums(fmt::format("{}/{}"sv, path, directory),
				   catalog.GetArtistReleases(artist.id, type),
				   false,
				   name, recursive, visit_directory, sink);
			return;
		}
	}

	if (rest.empty())
		for (const auto &i : artist_directories)
			EmitDirectory(visit_directory, path, i.first);

	/* the special directories are not included in recursive
	   walks, because that would be a lot of albums */
	WalkAlbums(path,
		   catalog.GetArtistReleases(artist.id, QobuzReleaseType::ALBUM),
		   false,
		   rest, recursive, visit_directory, sink);
}

void
QobuzDatabase::WalkPlaylists(std::string_view parent,
			     std::span<const QobuzPlaylist> playlists,
			     std::string_view name, bool recursive,
			     const VisitDirectory &visit_directory,
			     SongSink *sink) const
{
	const auto names = MakeQobuzNames(playlists);

	if (!name.empty()) {
		const auto &playlist = FindName(playlists,
						std::span<const std::string>{names},
						name);
		Found(QobuzItemId::Type::PLAYLIST, playlist.id);
		if (sink != nullptr)
			sink->AddPlaylist(catalog.GetPlaylistTracks(playlist.id));
		return;
	}

	for (const auto &i : names)
		EmitDirectory(visit_directory, parent, i);

	if (recursive && sink != nullptr)
		for (const auto &i : Limit(playlists, MAX_CONTAINERS))
			sink->Add(catalog.GetPlaylistTracks(i.id));
}

void
QobuzDatabase::WalkFeaturedPlaylists(std::string_view parent,
				     std::string_view rest, bool recursive,
				     const VisitDirectory &visit_directory,
				     SongSink *sink) const
{
	/* the first one has no id, which means "no category" */
	std::vector<QobuzPlaylistTag> tags;
	tags.push_back(QobuzPlaylistTag{{}, std::string{ALL}});
	for (auto &i : catalog.GetPlaylistTags())
		tags.push_back(std::move(i));

	const auto names = MakeQobuzNames(tags);

	if (rest.empty()) {
		if (recursive && sink != nullptr)
			throw std::runtime_error{"Too many songs; please choose a category"};

		for (const auto &i : names)
			EmitDirectory(visit_directory, parent, i);
		return;
	}

	const auto [tag_name, name] = Split(rest, '/');
	const auto &tag = FindName(std::span<const QobuzPlaylistTag>{tags},
				   std::span<const std::string>{names},
				   tag_name);
	WalkPlaylists(fmt::format("{}/{}"sv, parent, tag_name),
		      catalog.GetFeaturedPlaylists(tag.id),
		      name, recursive, visit_directory, sink);
}

void
QobuzDatabase::WalkDiscover(std::string_view rest, bool recursive,
			    const VisitDirectory &visit_directory,
			    SongSink *sink) const
{
	if (rest.empty()) {
		if (recursive && sink != nullptr)
			throw std::runtime_error{"Too many songs; please choose a list"};

		for (const auto &i : featured)
			EmitDirectory(visit_directory, DISCOVER, i.first);
		EmitDirectory(visit_directory, DISCOVER, PLAYLISTS);
		return;
	}

	const auto [first, name] = Split(rest, '/');
	const auto path = fmt::format("{}/{}"sv, DISCOVER, first);

	if (first == PLAYLISTS) {
		WalkFeaturedPlaylists(path, name, recursive,
				      visit_directory, sink);
		return;
	}

	for (const auto &[directory, type] : featured) {
		if (first == directory) {
			WalkAlbums(path, catalog.GetFeaturedAlbums(type), true,
				   name, recursive, visit_directory, sink);
			return;
		}
	}

	ThrowNotFound("No such directory");
}

void
QobuzDatabase::Walk(std::string_view uri, bool recursive,
		    const VisitDirectory &visit_directory,
		    SongSink *sink) const
{
	if (uri.empty()) {
		for (const auto i : {ALBUMS, ARTISTS, DISCOVER, PLAYLISTS, TRACKS})
			EmitDirectory(visit_directory, {}, i);

		if (recursive && sink != nullptr)
			VisitCollection(*sink);
		return;
	}

	const auto [top, rest] = Split(uri, '/');

	if (top == ALBUMS) {
		WalkAlbums(ALBUMS, catalog.GetFavoriteAlbums(), true,
			   rest, recursive, visit_directory, sink);
	} else if (top == ARTISTS) {
		const auto artists = catalog.GetFavoriteArtists();
		const auto names = MakeQobuzNames(artists);

		if (rest.empty()) {
			if (recursive && sink != nullptr)
				throw std::runtime_error{"Too many songs; please choose an artist"};

			for (const auto &i : names)
				EmitDirectory(visit_directory, ARTISTS, i);
			return;
		}

		const auto [name, in_artist] = Split(rest, '/');
		const auto &artist = FindName(std::span<const QobuzArtist>{artists},
					      std::span<const std::string>{names},
					      name);
		WalkArtist(fmt::format("{}/{}"sv, ARTISTS, name), artist,
			   in_artist, recursive, visit_directory, sink);
	} else if (top == DISCOVER) {
		WalkDiscover(rest, recursive, visit_directory, sink);
	} else if (top == PLAYLISTS) {
		WalkPlaylists(PLAYLISTS, catalog.GetPlaylists(),
			      rest, recursive, visit_directory, sink);
	} else if (top == ALBUM && IsQobuzId(rest)) {
		Found(QobuzItemId::Type::ALBUM, rest);
		if (sink != nullptr) {
			const auto album = catalog.GetAlbum(rest);
			sink->Add(catalog.GetAlbumTracks({&album, 1}));
		}
	} else if (const auto [id, inside] = Split(rest, '/');
		   top == ARTIST && IsQobuzId(id)) {
		/* the name is not needed (and not known) */
		WalkArtist(fmt::format("{}/{}"sv, ARTIST, id),
			   QobuzArtist{std::string{id}, {}},
			   inside, recursive, visit_directory, sink);
	} else if (top == LABEL && IsQobuzId(id)) {
		if (inside.empty() && recursive && sink != nullptr)
			throw std::runtime_error{"Too many songs; please choose an album"};

		WalkAlbums(fmt::format("{}/{}"sv, LABEL, id),
			   catalog.GetLabelAlbums(id), true,
			   inside, recursive, visit_directory, sink);
	} else if (uri == TRACKS) {
		if (sink != nullptr)
			sink->Add(catalog.GetFavoriteTracks());
	} else
		ThrowNotFound("No such directory");
}

QobuzItemId
QobuzDatabase::Resolve(std::string_view uri) const
{
	if (!mount_point.empty()) {
		if (!uri.starts_with(mount_point))
			ThrowNotFound("Not a directory of Qobuz");

		uri.remove_prefix(mount_point.size());
		if (!uri.starts_with('/'))
			ThrowNotFound("Not a directory of Qobuz");

		uri.remove_prefix(1);
	}

	std::optional<QobuzItemId> result;

	resolving = &result;
	AtScopeExit(this) { resolving = nullptr; };

	Walk(uri, false, {}, nullptr);

	if (!result)
		ThrowNotFound("Not an album, artist or playlist");

	return std::move(*result);
}

void
QobuzDatabase::VisitCollection(SongSink &sink) const
{
	sink.Add(GetAlbumTracks(catalog.GetFavoriteAlbums()));
	sink.Add(catalog.GetFavoriteTracks());
}

std::vector<QobuzArtist>
QobuzDatabase::FindArtist(const StringFilter &name) const
{
	for (auto &i : catalog.GetFavoriteArtists())
		if (name.Match(i.name.c_str()))
			return {std::move(i)};

	for (auto &i : catalog.GetFavoriteAlbums())
		if (IsQobuzId(i.artist.id) &&
		    name.Match(i.artist.name.c_str()))
			return {std::move(i.artist)};

	for (auto &i : catalog.SearchArtists(name.GetValue()))
		if (name.Match(i.name.c_str()))
			return {std::move(i)};

	return {};
}

std::vector<QobuzAlbum>
QobuzDatabase::GetAllAlbums(const QobuzArtist &artist) const
{
	auto albums = catalog.GetFavoriteAlbums();
	std::erase_if(albums, [&artist](const auto &i){
		return i.artist.id != artist.id;
	});

	const std::size_t n_favorites = albums.size();
	for (auto &i : catalog.GetArtistReleases(artist.id, QobuzReleaseType::ALBUM))
		if (std::none_of(albums.begin(), std::next(albums.begin(), n_favorites),
				 [&i](const auto &j){ return i.id == j.id; }))
			albums.emplace_back(std::move(i));

	return albums;
}

std::vector<QobuzAlbum>
QobuzDatabase::FindAlbums(const QobuzQuery &query) const
{
	const auto no_match = [&query](const auto &i){
		return query.album != nullptr &&
			!query.album->Match(i.title.c_str());
	};

	if (!query.album_id.empty()) {
		std::vector<QobuzAlbum> albums;
		albums.emplace_back(catalog.GetAlbum(query.album_id));
		std::erase_if(albums, no_match);
		return albums;
	}

	const auto find_releases = [this, &query, &no_match](const QobuzArtist &artist){
		auto albums = GetAllAlbums(artist);
		std::erase_if(albums, no_match);

		if (albums.empty() && query.album != nullptr) {
			/* maybe it is one of the other kinds of
			   releases */
			for (const auto &i : artist_directories) {
				albums = catalog.GetArtistReleases(artist.id, i.second);
				std::erase_if(albums, no_match);
				if (!albums.empty())
					break;
			}
		}

		return albums;
	};

	if (!query.artist_id.empty())
		/* the name is not needed (and not known) */
		return find_releases(QobuzArtist{std::string{query.artist_id}, {}});

	if (query.artist != nullptr) {
		for (const auto &artist : FindArtist(*query.artist)) {
			auto albums = find_releases(artist);
			if (!albums.empty())
				return albums;
		}
	}

	if (query.album == nullptr)
		return {};

	auto albums = catalog.GetFavoriteAlbums();
	std::erase_if(albums, no_match);

	for (auto &i : catalog.SearchAlbums(query.text))
		if (!no_match(i) &&
		    std::none_of(albums.begin(), albums.end(),
				 [&i](const auto &j){ return i.id == j.id; }))
			albums.emplace_back(std::move(i));

	if (albums.size() > MAX_SEARCH_ALBUMS)
		albums.resize(MAX_SEARCH_ALBUMS);

	return albums;
}

void
QobuzDatabase::Search(const SongFilter &filter, SongSink &sink) const
{
	const QobuzQuery query{filter};

	if (query.impossible)
		return;

	if (!query.track_id.empty()) {
		const auto track = catalog.GetTrack(query.track_id);
		sink.Add({&track, 1});
		return;
	}

	if (!query.album_id.empty() || !query.artist_id.empty()) {
		/* Qobuz's search knows no ids, but the albums do */
		sink.Add(GetAlbumTracks(FindAlbums(query)));
		return;
	}

	if (query.text.empty()) {
		/* Qobuz can't search for this; look only in the
		   user's collection */
		VisitCollection(sink);
		return;
	}

	if (!query.has_title) {
		sink.Add(GetAlbumTracks(FindAlbums(query)));

		if (query.artist != nullptr && !sink.empty())
			return;
	}

	sink.Add(catalog.SearchTracks(query.text));
}

void
QobuzDatabase::Prefetch(const DatabaseSelection &selection,
			bool want_songs) const
{
	if (!ScopeAllowPending::IsAllowed())
		return;

	try {
		DoVisit(selection, {},
			want_songs
			? VisitSong{[](const LightSong &){}}
			: VisitSong{});
	} catch (const OperationPending &) {
		throw;
	} catch (...) {
		/* ignore errors for now; they are cached and will be
		   thrown again by the "real" DoVisit() call */
	}
}

void
QobuzDatabase::Visit(const DatabaseSelection &selection,
		     VisitDirectory visit_directory,
		     VisitSong visit_song,
		     VisitPlaylist) const
{
	Prefetch(selection, !!visit_song);

	/* once the visitor has been called, this method must not be
	   interrupted */
	const ScopeAllowPending no_pending{false};

	/* the helper emulates "sort" and "window" */
	DatabaseSelection helper_selection{selection};
	helper_selection.uri.clear();
	helper_selection.filter = nullptr;
	DatabaseVisitorHelper helper{std::move(helper_selection), visit_song};

	if (!mounted || !selection.uri.empty() || !selection.recursive) {
		DoVisit(selection, visit_directory, visit_song);
		helper.Commit();
		return;
	}

	/* errors from Qobuz must not prevent the caller from visiting
	   the other database, but errors thrown by the visitor must
	   be passed on */
	bool visitor_error = false;
	const auto wrap = [&visitor_error](const auto &f){
		return [&visitor_error, &f](const auto &i){
			try {
				f(i);
			} catch (...) {
				visitor_error = true;
				throw;
			}
		};
	};

	try {
		DoVisit(selection,
			visit_directory ? VisitDirectory{wrap(visit_directory)} : VisitDirectory{},
			visit_song ? VisitSong{wrap(visit_song)} : VisitSong{});
	} catch (...) {
		if (visitor_error)
			throw;

		LogError(std::current_exception(), "Qobuz is not available");
	}

	helper.Commit();
}

void
QobuzDatabase::DoVisit(const DatabaseSelection &selection,
		       const VisitDirectory &visit_directory,
		       const VisitSong &visit_song) const
{
	SongSink sink{selection.filter, visit_song};

	if (selection.uri.empty() && selection.recursive &&
	    selection.filter != nullptr && !selection.filter->IsEmpty()) {
		if (visit_song)
			Search(*selection.filter, sink);
	} else
		Walk(selection.uri, selection.recursive, visit_directory,
		     visit_song ? &sink : nullptr);
}

static constexpr bool
IsArtistTag(TagType type) noexcept
{
	return type == TAG_ARTIST || type == TAG_ARTIST_SORT ||
		type == TAG_ALBUM_ARTIST || type == TAG_ALBUM_ARTIST_SORT;
}

/**
 * Is this tag known without loading the tracks of an album?
 */
static constexpr bool
IsAlbumTag(TagType type) noexcept
{
	return IsArtistTag(type) || type == TAG_ALBUM ||
		type == TAG_ALBUM_SORT || type == TAG_DATE ||
		type == TAG_COMMENT ||
		type == TAG_QOBUZ_ALBUMID || type == TAG_QOBUZ_ARTISTID ||
		/* nothing from Qobuz has these, and knowing that
		   needs no tracks either; clients which combine
		   Qobuz with Tidal group by them */
		type == TAG_TIDAL_ALBUMID || type == TAG_TIDAL_ARTISTID;
}

/**
 * May all values of this tag be listed from the user's favorite
 * artists, without their albums?
 */
static constexpr bool
IsArtistListTag(TagType type) noexcept
{
	return IsArtistTag(type) || type == TAG_QOBUZ_ARTISTID ||
		type == TAG_TIDAL_ARTISTID;
}

[[gnu::pure]]
static bool
IsAlbumFilter(const SongFilter &filter) noexcept
{
	return std::all_of(filter.GetItems().begin(), filter.GetItems().end(),
			   [](const auto &i){
		const auto *t = dynamic_cast<const TagSongFilter *>(i.get());
		return t != nullptr && IsAlbumTag(t->GetTagType());
	});
}

/**
 * @param artist_id the artist whose albums were asked for (if any);
 * an album may be listed for an artist who is not its main artist
 */
static Tag
MakeAlbumTag(const QobuzAlbum &album, std::string_view artist_id={}) noexcept
{
	TagBuilder b;
	b.AddItem(TAG_ARTIST, album.artist.name);
	b.AddItem(TAG_ALBUM_ARTIST, album.artist.name);
	b.AddItem(TAG_ALBUM, album.title);
	if (!album.date.empty())
		b.AddItem(TAG_DATE, album.date);

	/* like MakeTrackTag(), ignore "metadata_to_use" */
	b.AddItemUnchecked(TAG_COMMENT,
			   album.hires ? "QOBUZ HI-RES"sv : "QOBUZ"sv);
	b.AddItemUnchecked(TAG_QOBUZ_ALBUMID, album.id);
	if (!album.artist.id.empty())
		b.AddItemUnchecked(TAG_QOBUZ_ARTISTID, album.artist.id);
	if (!artist_id.empty() && artist_id != album.artist.id)
		b.AddItemUnchecked(TAG_QOBUZ_ARTISTID, artist_id);

	return b.Commit();
}

RecursiveMap<std::string>
QobuzDatabase::CollectUniqueTags(const DatabaseSelection &selection,
				 std::span<const TagType> tag_types) const
{
	if (!mounted)
		return DoCollectUniqueTags(selection, tag_types);

	try {
		return DoCollectUniqueTags(selection, tag_types);
	} catch (const OperationPending &) {
		throw;
	} catch (...) {
		LogError(std::current_exception(), "Qobuz is not available");
		return {};
	}
}

RecursiveMap<std::string>
QobuzDatabase::DoCollectUniqueTags(const DatabaseSelection &selection,
				   std::span<const TagType> tag_types) const
{
	const auto *const filter = selection.filter;
	const bool filtered = filter != nullptr && !filter->IsEmpty();

	if (filtered && QobuzQuery{*filter}.impossible)
		return {};

	if (!selection.uri.empty() ||
	    !std::all_of(tag_types.begin(), tag_types.end(), IsAlbumTag) ||
	    (filtered && !IsAlbumFilter(*filter)))
		return ::CollectUniqueTags(*this, selection, tag_types);

	/* fast path: the album metadata is enough */

	RecursiveMap<std::string> result;
	std::vector<QobuzAlbum> albums;
	std::string_view artist_id;

	if (filtered) {
		const QobuzQuery query{*filter};
		artist_id = query.artist_id;

		if (!query.album_id.empty() || !query.artist_id.empty())
			albums = FindAlbums(query);
		else if (!query.text.empty())
			albums = query.artist != nullptr || query.album != nullptr
				? FindAlbums(query)
				: catalog.SearchAlbums(query.text);
		else
			albums = catalog.GetFavoriteAlbums();
	} else {
		albums = catalog.GetFavoriteAlbums();

		if (std::all_of(tag_types.begin(), tag_types.end(), IsArtistListTag))
			for (const auto &i : catalog.GetFavoriteArtists()) {
				TagBuilder b;
				b.AddItem(TAG_ARTIST, i.name);
				b.AddItemUnchecked(TAG_QOBUZ_ARTISTID, i.id);
				::CollectUniqueTags(result, b.Commit(), tag_types);
			}
	}

	for (const auto &i : albums) {
		const auto tag = MakeAlbumTag(i, artist_id);
		if (MatchQobuzSong(filter, LightSong{"", tag}))
			::CollectUniqueTags(result, tag, tag_types);
	}

	return result;
}

const DatabasePlugin qobuz_db_plugin = {
	"qobuz",
	DatabasePlugin::FLAG_MAIN_THREAD_ONLY,
	QobuzDatabase::Create,
};

DatabasePtr
CreateMountedQobuzDatabase(EventLoop &event_loop, DatabaseListener &listener,
			   std::string_view mount_point)
{
	return std::make_unique<QobuzDatabase>(event_loop, listener, true,
					       mount_point);
}

void
PrefetchQobuzDatabase(const Database &db, const DatabaseSelection &selection)
{
	static_cast<const QobuzDatabase &>(db).Prefetch(selection, true);
}

QobuzCatalog *
GetQobuzCatalog() noexcept
{
	return global_qobuz_database != nullptr
		? &global_qobuz_database->GetCatalog()
		: nullptr;
}

QobuzItemId
ResolveQobuzDirectory(std::string_view uri)
{
	if (global_qobuz_database == nullptr)
		ThrowNotFound("No Qobuz database");

	return global_qobuz_database->Resolve(uri);
}

bool
IsQobuzPlaylist(std::string_view name) noexcept
{
	return global_qobuz_database != nullptr &&
		IsQobuzPlaylistName(name);
}

bool
IsQobuzTrack(std::string_view uri) noexcept
{
	return global_qobuz_database != nullptr &&
		!ParseQobuzTrackUri(uri).empty();
}

std::string_view
ReadQobuzCover(std::string_view uri)
{
	return global_qobuz_database->GetCatalog().GetCover(ParseQobuzTrackUri(uri));
}

bool
IsQobuzDatabaseEnabled() noexcept
{
	return global_qobuz_database != nullptr;
}

QobuzInfo
ReadQobuzInfo(QobuzInfoType type, std::string_view id)
{
	return global_qobuz_database->GetCatalog().GetInfo(type, id);
}
