// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#include "TidalDatabasePlugin.hxx"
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
#include "event/PendingOperation.hxx"
#include "db/VHelper.hxx"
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

#include <algorithm>
#include <functional>
#include <set>
#include <string>
#include <utility>

using std::string_view_literals::operator""sv;

static constexpr Domain tidal_db_domain("tidal_db");

/* the names of the top-level directories */
static constexpr auto ALBUMS = "Albums"sv;
static constexpr auto ARTISTS = "Artists"sv;
static constexpr auto EXPLORE = "Explore"sv;
static constexpr auto FOR_YOU = "For You"sv;
static constexpr auto GENRES = "Genres"sv;
static constexpr auto HIRES = "HiRes"sv;
static constexpr auto HOME = "Home"sv;
static constexpr auto MIXES = "Mixes"sv;
static constexpr auto MIXES_AND_RADIO = "Mixes & Radio"sv;
static constexpr auto MOODS = "Moods"sv;
static constexpr auto NEW_RELEASES = "New Releases"sv;
static constexpr auto PLAYLISTS = "Playlists"sv;
static constexpr auto TRACKS = "Tracks"sv;

/**
 * The top-level directories which show one of Tidal's pages, and the
 * API paths of these pages.
 */
static constexpr std::pair<std::string_view, std::string_view> pages[] = {
	{EXPLORE, "pages/explore"sv},
	{FOR_YOU, "pages/for_you"sv},
	{GENRES, "pages/genre_page"sv},
	{HIRES, "pages/hires"sv},
	{MOODS, "pages/moods"sv},
};

/**
 * These directories are not listed, because any id can be appended to
 * them.  They are meant to be used by scripts and by clients which
 * know the tags "TIDAL_ALBUMID" and "TIDAL_ARTISTID".
 */
static constexpr auto ALBUM = "Album"sv;
static constexpr auto ARTIST = "Artist"sv;
static constexpr auto TRACK_RADIO = "Track Radio"sv;

/* the names of special directories inside an artist */
static constexpr auto RADIO = "Radio"sv;
static constexpr auto SIMILAR = "Similar Artists"sv;
static constexpr auto SINGLES = "Singles & EPs"sv;
static constexpr auto TOP_TRACKS = "Top Tracks"sv;

/**
 * Do not load the tracks of more than this number of albums (or
 * playlists) at a time, because each one needs a HTTP request, and
 * MPD can't handle other clients meanwhile.
 */
static constexpr std::size_t MAX_CONTAINERS = 150;

/**
 * Do not load more than this number of albums found by a search.
 */
static constexpr std::size_t MAX_SEARCH_ALBUMS = 20;

namespace {

/**
 * A #LightSong which owns all of its data.
 */
struct TidalSongData {
	const TidalTrack track;

	explicit TidalSongData(TidalTrack &&_track) noexcept
		:track(std::move(_track)) {}
};

struct TidalSong final : TidalSongData, LightSong {
	explicit TidalSong(TidalTrack &&_track) noexcept
		:TidalSongData(std::move(_track)),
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

	void Add(std::span<const TidalTrack> tracks) {
		for (const auto &i : tracks) {
			const LightSong song{i.uri.c_str(), i.tag};
			if (MatchTidalSong(filter, song) &&
			    seen.emplace(i.uri).second)
				visit_song(song);
		}
	}

	/**
	 * Like Add(), but keep duplicates, because they are
	 * intentional in a playlist.
	 */
	void AddPlaylist(std::span<const TidalTrack> tracks) {
		for (const auto &i : tracks) {
			const LightSong song{i.uri.c_str(), i.tag};
			if (MatchTidalSong(filter, song))
				visit_song(song);
		}
	}
};

class TidalDatabase;

/**
 * The instance used by the functions in Glue.hxx.
 */
TidalDatabase *global_tidal_database;

class TidalDatabase final : public Database {
	DatabaseListener &listener;

	/**
	 * This is only a cache, therefore it can be modified by
	 * "const" methods.  It is not protected by a mutex because
	 * this plugin sets #FLAG_MAIN_THREAD_ONLY.
	 */
	mutable TidalCatalog catalog;

	unsigned update_id = 0;

	/**
	 * Is this instance mounted inside another database?  See
	 * CreateMountedTidalDatabase().
	 */
	const bool mounted;

	/**
	 * The name of the directory in which this instance is
	 * mounted, or empty.
	 */
	const std::string mount_point;

	/**
	 * If set, then Walk() does not visit anything, but stores
	 * here what the directory is; see Resolve().
	 */
	mutable std::optional<TidalItemId> *resolving = nullptr;

public:
	TidalDatabase(EventLoop &event_loop, DatabaseListener &_listener,
		      bool _mounted, std::string_view _mount_point={}) noexcept
		:Database(tidal_db_plugin), listener(_listener),
		 catalog(event_loop),
		 mounted(_mounted), mount_point(_mount_point) {
		if (global_tidal_database == nullptr)
			global_tidal_database = this;
	}

	~TidalDatabase() noexcept override {
		if (global_tidal_database == this)
			global_tidal_database = nullptr;
	}

	TidalCatalog &GetCatalog() const noexcept {
		return catalog;
	}

	/**
	 * Implements ResolveTidalDirectory().
	 */
	TidalItemId Resolve(std::string_view uri) const;

	static DatabasePtr Create(EventLoop &main_event_loop, EventLoop &,
				  DatabaseListener &listener,
				  const ConfigBlock &) {
		return std::make_unique<TidalDatabase>(main_event_loop,
						       listener, false);
	}

	/* virtual methods from class Database */
	void Close() noexcept override {
		catalog.Clear();
	}

	const LightSong *GetSong(std::string_view uri) const override;

	void ReturnSong(const LightSong *song) const noexcept override {
		delete static_cast<const TidalSong *>(song);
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

private:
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
			std::span<const TidalAlbum> albums, bool with_artist,
			std::string_view name, bool recursive,
			const VisitDirectory &visit_directory,
			SongSink *sink) const;

	void WalkArtists(std::string_view parent,
			 std::span<const TidalArtist> artists,
			 std::string_view rest, bool recursive,
			 const VisitDirectory &visit_directory,
			 SongSink *sink) const;

	void WalkArtist(std::string_view path, const TidalArtist &artist,
			std::string_view rest, bool recursive,
			const VisitDirectory &visit_directory,
			SongSink *sink) const;

	/**
	 * To be called by Walk() when it has arrived at an album,
	 * artist, mix or playlist.
	 *
	 * @return true if this is all the caller wanted to know,
	 * i.e. nothing shall be visited
	 */
	bool Found(TidalItemId::Type type, std::string_view id) const {
		if (resolving == nullptr)
			return false;

		*resolving = TidalItemId{type, std::string{id}};
		return true;
	}

	/**
	 * @param mixes are these mixes?
	 */
	void WalkPlaylists(std::string_view parent,
			   std::span<const TidalPlaylist> playlists,
			   bool mixes,
			   std::string_view name, bool recursive,
			   const VisitDirectory &visit_directory,
			   SongSink *sink) const;

	/**
	 * Visit one of Tidal's pages: its titled lists are
	 * directories, and so are its links to other pages.
	 *
	 * @param api_path see TidalCatalog::GetPage()
	 */
	void WalkPage(std::string_view parent, std::string_view api_path,
		      std::string_view rest, bool recursive,
		      const VisitDirectory &visit_directory,
		      SongSink *sink) const;

	void WalkPage(std::string_view parent, TidalPage page,
		      std::string_view rest, bool recursive,
		      const VisitDirectory &visit_directory,
		      SongSink *sink) const;

	/**
	 * Visit a list with items of several kinds.
	 */
	void WalkMixed(std::string_view parent,
		       const TidalPageModule &module,
		       std::string_view rest, bool recursive,
		       const VisitDirectory &visit_directory,
		       SongSink *sink) const;

	void WalkPageModule(std::string_view parent,
			    const TidalPageModule &module,
			    std::string_view rest, bool recursive,
			    const VisitDirectory &visit_directory,
			    SongSink *sink) const;

	/**
	 * Visit a list of links to pages.
	 */
	void WalkPageLinks(std::string_view parent,
			   std::span<const TidalPlaylist> links,
			   std::string_view rest, bool recursive,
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
	std::vector<TidalArtist> FindArtist(const StringFilter &name) const;

	/**
	 * Returns all albums of the given artist, beginning with
	 * those in the user's collection.
	 */
	std::vector<TidalAlbum> GetAllAlbums(const TidalArtist &artist) const;

	/**
	 * Find albums which may match the query.
	 */
	std::vector<TidalAlbum> FindAlbums(const TidalQuery &query) const;

	std::vector<TidalTrack> GetAlbumTracks(std::span<const TidalAlbum> albums,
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

	FmtWarning(tidal_db_domain,
		   "Loading only the first {} of {} albums/playlists",
		   max, items.size());
	return items.first(max);
}

std::vector<TidalTrack>
TidalDatabase::GetAlbumTracks(std::span<const TidalAlbum> albums,
			      std::size_t max) const
{
	return catalog.GetAlbumTracks(Limit(albums, max));
}

const LightSong *
TidalDatabase::GetSong(std::string_view uri) const
{
	const auto id = ParseTidalTrackUri(uri);
	if (id.empty())
		ThrowNotFound("No such song");

	return new TidalSong(catalog.GetTrack(id));
}

unsigned
TidalDatabase::Update(const char *, bool)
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
TidalDatabase::WalkAlbums(std::string_view parent,
			  std::span<const TidalAlbum> albums, bool with_artist,
			  std::string_view name, bool recursive,
			  const VisitDirectory &visit_directory,
			  SongSink *sink) const
{
	const auto names = MakeTidalNames(albums, with_artist);

	if (!name.empty()) {
		const auto &album = FindName(albums, std::span<const std::string>{names}, name);
		if (Found(TidalItemId::Type::ALBUM, album.id))
			return;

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
TidalDatabase::WalkArtists(std::string_view parent,
			   std::span<const TidalArtist> artists,
			   std::string_view rest, bool recursive,
			   const VisitDirectory &visit_directory,
			   SongSink *sink) const
{
	const auto names = MakeTidalNames(artists);

	if (rest.empty()) {
		if (recursive && sink != nullptr)
			throw std::runtime_error{"Too many songs; please choose an artist"};

		for (const auto &i : names)
			EmitDirectory(visit_directory, parent, i);
		return;
	}

	const auto [name, in_artist] = Split(rest, '/');
	const auto &artist = FindName(artists,
				      std::span<const std::string>{names},
				      name);
	WalkArtist(fmt::format("{}/{}"sv, parent, name), artist,
		   in_artist, recursive, visit_directory, sink);
}

void
TidalDatabase::WalkArtist(std::string_view path, const TidalArtist &artist,
			  std::string_view rest, bool recursive,
			  const VisitDirectory &visit_directory,
			  SongSink *sink) const
{
	if (rest.empty() && Found(TidalItemId::Type::ARTIST, artist.id))
		return;

	if (const auto [dir, name] = Split(rest, '/'); dir == SINGLES) {
		WalkAlbums(fmt::format("{}/{}"sv, path, SINGLES),
			   catalog.GetArtistSingles(artist.id), false,
			   name, recursive, visit_directory, sink);
		return;
	}

	if (rest == TOP_TRACKS) {
		if (sink != nullptr)
			sink->Add(catalog.GetArtistTopTracks(artist.id));
		return;
	}

	if (rest == RADIO) {
		if (sink != nullptr)
			sink->Add(catalog.GetArtistRadio(artist.id));
		return;
	}

	if (const auto [dir, name] = Split(rest, '/'); dir == SIMILAR) {
		WalkArtists(fmt::format("{}/{}"sv, path, SIMILAR),
			    catalog.GetSimilarArtists(artist.id),
			    name, recursive, visit_directory, sink);
		return;
	}

	if (rest.empty())
		for (const auto i : {TOP_TRACKS, RADIO, SIMILAR, SINGLES})
			EmitDirectory(visit_directory, path, i);

	/* the special directories are not included in recursive walks,
	   because most of their songs are on the albums as well */
	WalkAlbums(path, catalog.GetArtistAlbums(artist.id), false,
		   rest, recursive, visit_directory, sink);
}

void
TidalDatabase::WalkPlaylists(std::string_view parent,
			     std::span<const TidalPlaylist> playlists,
			     bool mixes,
			     std::string_view name, bool recursive,
			     const VisitDirectory &visit_directory,
			     SongSink *sink) const
{
	const auto get_tracks = [this, mixes](std::string_view id){
		return mixes
			? catalog.GetMixTracks(id)
			: catalog.GetPlaylistTracks(id);
	};

	const auto names = MakeTidalNames(playlists);

	if (!name.empty()) {
		const auto &playlist = FindName(playlists,
						std::span<const std::string>{names},
						name);
		if (Found(mixes
			  ? TidalItemId::Type::MIX
			  : TidalItemId::Type::PLAYLIST,
			  playlist.id))
			return;

		if (sink != nullptr)
			sink->AddPlaylist(get_tracks(playlist.id));
		return;
	}

	for (const auto &i : names)
		EmitDirectory(visit_directory, parent, i);

	if (recursive && sink != nullptr)
		for (const auto &i : Limit(playlists, MAX_CONTAINERS))
			sink->Add(get_tracks(i.id));
}

/**
 * The name of a list without a title.
 */
static constexpr std::string_view
GetDefaultTitle(TidalPageModule::Type type) noexcept
{
	using Type = TidalPageModule::Type;

	switch (type) {
	case Type::ALBUMS:
		return "Albums"sv;

	case Type::ARTISTS:
		return "Artists"sv;

	case Type::PLAYLISTS:
		return "Playlists"sv;

	case Type::MIXES:
		return "Mixes"sv;

	case Type::TRACKS:
		return "Tracks"sv;

	case Type::LINKS:
	case Type::MIXED:
		break;
	}

	return "More"sv;
}

/**
 * Like MakeTidalNames(), but the ids (which are appended to duplicate
 * names) may contain slashes.
 */
static std::vector<std::string>
MakePageNames(std::span<const TidalPlaylist> items)
{
	auto names = MakeTidalNames(items);
	for (auto &i : names)
		i = MakeTidalPathSegment(i);
	return names;
}

void
TidalDatabase::WalkPageLinks(std::string_view parent,
			     std::span<const TidalPlaylist> links,
			     std::string_view rest, bool recursive,
			     const VisitDirectory &visit_directory,
			     SongSink *sink) const
{
	const auto names = MakePageNames(links);

	if (rest.empty()) {
		if (recursive && sink != nullptr)
			throw std::runtime_error{"Too many songs; please choose a directory"};

		for (const auto &i : names)
			EmitDirectory(visit_directory, parent, i);
		return;
	}

	const auto [name, in_page] = Split(rest, '/');
	const auto &link = FindName(links, std::span<const std::string>{names}, name);
	WalkPage(fmt::format("{}/{}"sv, parent, name), link.id,
		 in_page, recursive, visit_directory, sink);
}

void
TidalDatabase::WalkPageModule(std::string_view parent,
			      const TidalPageModule &module,
			      std::string_view rest, bool recursive,
			      const VisitDirectory &visit_directory,
			      SongSink *sink) const
{
	using Type = TidalPageModule::Type;

	switch (module.type) {
	case Type::ALBUMS:
		WalkAlbums(parent, module.albums, true,
			   rest, recursive, visit_directory, sink);
		break;

	case Type::ARTISTS:
		WalkArtists(parent, module.artists,
			    rest, recursive, visit_directory, sink);
		break;

	case Type::PLAYLISTS:
		WalkPlaylists(parent, module.playlists,
			      false,
			      rest, recursive, visit_directory, sink);
		break;

	case Type::MIXES:
		WalkPlaylists(parent, module.playlists,
			      true,
			      rest, recursive, visit_directory, sink);
		break;

	case Type::TRACKS:
		if (!rest.empty())
			ThrowNotFound("No such directory");

		if (sink != nullptr)
			sink->Add(module.tracks);
		break;

	case Type::LINKS:
		WalkPageLinks(parent, module.playlists,
			      rest, recursive, visit_directory, sink);
		break;

	case Type::MIXED:
		WalkMixed(parent, module,
			  rest, recursive, visit_directory, sink);
		break;
	}
}

void
TidalDatabase::WalkMixed(std::string_view parent,
			 const TidalPageModule &module,
			 std::string_view rest, bool recursive,
			 const VisitDirectory &visit_directory,
			 SongSink *sink) const
{
	using Type = TidalPageModule::Type;

	const auto album_names = MakeTidalNames(module.albums, true);
	const auto artist_names = MakeTidalNames(module.artists);
	const auto playlist_names = MakeTidalNames(module.playlists);
	const auto mix_names = MakeTidalNames(module.mixes);

	/* the names are unique only among items of the same kind */
	std::vector<std::string> names;
	names.reserve(module.order.size());

	std::map<std::string, unsigned, std::less<>> count;
	for (const auto &i : module.order) {
		const auto &kind_names = i.type == Type::ALBUMS
			? album_names
			: i.type == Type::ARTISTS
			? artist_names
			: i.type == Type::PLAYLISTS
			? playlist_names
			: mix_names;
		names.emplace_back(kind_names[i.index]);
		++count[names.back()];
	}

	for (std::size_t i = 0; i < names.size(); ++i) {
		if (count.find(names[i])->second <= 1)
			continue;

		switch (module.order[i].type) {
		case Type::ALBUMS:
			names[i] += " (Album)"sv;
			break;

		case Type::ARTISTS:
			names[i] += " (Artist)"sv;
			break;

		case Type::PLAYLISTS:
			names[i] += " (Playlist)"sv;
			break;

		default:
			names[i] += " (Mix)"sv;
			break;
		}
	}

	if (rest.empty()) {
		if (recursive && sink != nullptr)
			throw std::runtime_error{"Too many songs; please choose a directory"};

		for (const auto &i : names)
			EmitDirectory(visit_directory, parent, i);

		if (sink != nullptr)
			sink->Add(module.tracks);
		return;
	}

	const auto [name, in_child] = Split(rest, '/');
	const auto &entry = FindName(std::span<const TidalPageModule::Entry>{module.order},
				     std::span<const std::string>{names}, name);

	if (entry.type == Type::ARTISTS) {
		WalkArtist(fmt::format("{}/{}"sv, parent, name),
			   module.artists[entry.index],
			   in_child, recursive, visit_directory, sink);
		return;
	}

	if (!in_child.empty())
		ThrowNotFound("No such directory");

	if (entry.type == Type::ALBUMS
	    ? Found(TidalItemId::Type::ALBUM, module.albums[entry.index].id)
	    : entry.type == Type::PLAYLISTS
	    ? Found(TidalItemId::Type::PLAYLIST, module.playlists[entry.index].id)
	    : Found(TidalItemId::Type::MIX, module.mixes[entry.index].id))
		return;

	if (sink == nullptr)
		return;

	switch (entry.type) {
	case Type::ALBUMS:
		sink->Add(catalog.GetAlbumTracks({&module.albums[entry.index], 1}));
		break;

	case Type::PLAYLISTS:
		sink->AddPlaylist(catalog.GetPlaylistTracks(module.playlists[entry.index].id));
		break;

	default:
		sink->AddPlaylist(catalog.GetMixTracks(module.mixes[entry.index].id));
		break;
	}
}

void
TidalDatabase::WalkPage(std::string_view parent, std::string_view api_path,
			std::string_view rest, bool recursive,
			const VisitDirectory &visit_directory,
			SongSink *sink) const
{
	WalkPage(parent, catalog.GetPage(api_path), rest,
		 recursive, visit_directory, sink);
}

void
TidalDatabase::WalkPage(std::string_view parent, TidalPage page,
			std::string_view rest, bool recursive,
			const VisitDirectory &visit_directory,
			SongSink *sink) const
{
	/* the directories of this page: its lists, and the links which
	   are not in a titled list; the "id" of a list is its index */
	std::vector<TidalPlaylist> children;
	for (std::size_t i = 0; i < page.modules.size(); ++i) {
		const auto &module = page.modules[i];

		if (module.type == TidalPageModule::Type::LINKS &&
		    module.title.empty())
			for (const auto &link : module.playlists)
				children.push_back(link);
		else
			children.push_back({
				fmt::format_int{i}.str(),
				std::string{module.title.empty()
					    ? GetDefaultTitle(module.type)
					    : std::string_view{module.title}},
			});
	}

	const auto names = MakePageNames(children);

	if (rest.empty()) {
		if (recursive && sink != nullptr)
			throw std::runtime_error{"Too many songs; please choose a directory"};

		for (const auto &i : names)
			EmitDirectory(visit_directory, parent, i);
		return;
	}

	const auto [name, in_child] = Split(rest, '/');
	const auto &child = FindName(std::span<const TidalPlaylist>{children},
				     std::span<const std::string>{names}, name);
	const auto path = fmt::format("{}/{}"sv, parent, name);

	if (IsValidTidalPagePath(child.id)) {
		WalkPage(path, child.id, in_child,
			 recursive, visit_directory, sink);
		return;
	}

	auto &module = page.modules[std::stoul(child.id)];
	catalog.CompletePageModule(module);
	WalkPageModule(path, module, in_child,
		       recursive, visit_directory, sink);
}

TidalItemId
TidalDatabase::Resolve(std::string_view uri) const
{
	if (!mount_point.empty()) {
		if (!uri.starts_with(mount_point))
			ThrowNotFound("Not a directory of Tidal");

		uri.remove_prefix(mount_point.size());
		if (!uri.starts_with('/'))
			ThrowNotFound("Not a directory of Tidal");

		uri.remove_prefix(1);
	}

	std::optional<TidalItemId> result;

	resolving = &result;
	AtScopeExit(this) { resolving = nullptr; };

	Walk(uri, false, {}, nullptr);

	if (!result)
		ThrowNotFound("Not an album, artist, mix or playlist");

	return std::move(*result);
}

void
TidalDatabase::Walk(std::string_view uri, bool recursive,
		    const VisitDirectory &visit_directory,
		    SongSink *sink) const
{
	if (uri.empty()) {
		for (const auto i : {ALBUMS, ARTISTS, EXPLORE, FOR_YOU, GENRES, HIRES, HOME, MIXES, MIXES_AND_RADIO, MOODS, NEW_RELEASES, PLAYLISTS, TRACKS})
			EmitDirectory(visit_directory, {}, i);

		if (recursive && sink != nullptr)
			VisitCollection(*sink);
		return;
	}

	const auto [top, rest] = Split(uri, '/');

	for (const auto &[name, api_path] : pages) {
		if (top == name) {
			WalkPage(top, api_path, rest,
				 recursive, visit_directory, sink);
			return;
		}
	}

	if (top == ALBUMS) {
		WalkAlbums(ALBUMS, catalog.GetFavoriteAlbums(), true,
			   rest, recursive, visit_directory, sink);
	} else if (top == ARTISTS) {
		WalkArtists(ARTISTS, catalog.GetFavoriteArtists(),
			    rest, recursive, visit_directory, sink);
	} else if (top == MIXES) {
		WalkPlaylists(MIXES, catalog.GetMixes(),
			      true,
			      rest, recursive, visit_directory, sink);
	} else if (top == HOME) {
		WalkPage(HOME, catalog.GetHome(), rest,
			 recursive, visit_directory, sink);
	} else if (top == MIXES_AND_RADIO) {
		WalkPlaylists(MIXES_AND_RADIO, catalog.GetFavoriteMixes(),
			      true,
			      rest, recursive, visit_directory, sink);
	} else if (top == NEW_RELEASES) {
		WalkAlbums(NEW_RELEASES, catalog.GetNewReleases(), true,
			   rest, recursive, visit_directory, sink);
	} else if (top == PLAYLISTS) {
		WalkPlaylists(PLAYLISTS, catalog.GetPlaylists(),
			      false,
			      rest, recursive, visit_directory, sink);
	} else if (top == ALBUM && IsTidalId(rest)) {
		if (Found(TidalItemId::Type::ALBUM, rest))
			return;

		if (sink != nullptr) {
			const auto album = catalog.GetAlbum(rest);
			sink->Add(catalog.GetAlbumTracks({&album, 1}));
		}
	} else if (const auto [id, in_artist] = Split(rest, '/');
		   top == ARTIST && IsTidalId(id)) {
		/* the name is not needed (and not known) */
		WalkArtist(fmt::format("{}/{}"sv, ARTIST, id),
			   TidalArtist{std::string{id}, {}},
			   in_artist, recursive, visit_directory, sink);
	} else if (top == TRACK_RADIO && IsTidalId(rest)) {
		if (sink != nullptr)
			sink->Add(catalog.GetTrackRadio(rest));
	} else if (uri == TRACKS) {
		if (sink != nullptr)
			sink->Add(catalog.GetFavoriteTracks());
	} else
		ThrowNotFound("No such directory");
}

void
TidalDatabase::VisitCollection(SongSink &sink) const
{
	sink.Add(GetAlbumTracks(catalog.GetFavoriteAlbums()));
	sink.Add(catalog.GetFavoriteTracks());
}

std::vector<TidalArtist>
TidalDatabase::FindArtist(const StringFilter &name) const
{
	for (auto &i : catalog.GetFavoriteArtists())
		if (name.Match(i.name.c_str()))
			return {std::move(i)};

	for (auto &i : catalog.GetFavoriteAlbums())
		if (name.Match(i.artist.name.c_str()))
			return {std::move(i.artist)};

	for (auto &i : catalog.SearchArtists(name.GetValue()))
		if (name.Match(i.name.c_str()))
			return {std::move(i)};

	return {};
}

std::vector<TidalAlbum>
TidalDatabase::GetAllAlbums(const TidalArtist &artist) const
{
	auto albums = catalog.GetFavoriteAlbums();
	std::erase_if(albums, [&artist](const auto &i){
		return i.artist.id != artist.id;
	});

	const std::size_t n_favorites = albums.size();
	for (auto &i : catalog.GetArtistAlbums(artist.id))
		if (std::none_of(albums.begin(), std::next(albums.begin(), n_favorites),
				 [&i](const auto &j){ return i.id == j.id; }))
			albums.emplace_back(std::move(i));

	return albums;
}

std::vector<TidalAlbum>
TidalDatabase::FindAlbums(const TidalQuery &query) const
{
	const auto no_match = [&query](const auto &i){
		return query.album != nullptr &&
			!query.album->Match(i.title.c_str());
	};

	if (!query.album_id.empty()) {
		std::vector<TidalAlbum> albums;
		albums.emplace_back(catalog.GetAlbum(query.album_id));
		std::erase_if(albums, no_match);
		return albums;
	}

	if (!query.artist_id.empty()) {
		const TidalArtist artist{std::string{query.artist_id}, {}};
		auto albums = GetAllAlbums(artist);
		std::erase_if(albums, no_match);

		if (albums.empty() && query.album != nullptr) {
			albums = catalog.GetArtistSingles(artist.id);
			std::erase_if(albums, no_match);
		}

		return albums;
	}

	if (query.artist != nullptr) {
		for (const auto &artist : FindArtist(*query.artist)) {
			auto albums = GetAllAlbums(artist);
			std::erase_if(albums, no_match);

			if (albums.empty() && query.album != nullptr) {
				albums = catalog.GetArtistSingles(artist.id);
				std::erase_if(albums, no_match);
			}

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
TidalDatabase::Search(const SongFilter &filter, SongSink &sink) const
{
	const TidalQuery query{filter};

	if (query.impossible)
		return;

	if (!query.track_id.empty()) {
		const auto track = catalog.GetTrack(query.track_id);
		sink.Add({&track, 1});
		return;
	}

	if (!query.album_id.empty() ||
	    /* with a title, Tidal's search is cheaper than loading
	       all albums of the artist */
	    (!query.artist_id.empty() && !query.has_title)) {
		sink.Add(GetAlbumTracks(FindAlbums(query)));
		return;
	}

	if (query.text.empty()) {
		/* Tidal can't search for this; look only in the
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
TidalDatabase::Prefetch(const DatabaseSelection &selection,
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
TidalDatabase::Visit(const DatabaseSelection &selection,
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

	/* errors from Tidal must not prevent the caller from visiting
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

		LogError(std::current_exception(), "Tidal is not available");
	}

	helper.Commit();
}

void
TidalDatabase::DoVisit(const DatabaseSelection &selection,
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
		type == TAG_TIDAL_ALBUMID || type == TAG_TIDAL_ARTISTID ||
		/* nothing from Tidal has these, and knowing that
		   needs no tracks either; clients which combine
		   Tidal with Qobuz group by them */
		type == TAG_QOBUZ_ALBUMID || type == TAG_QOBUZ_ARTISTID;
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
MakeAlbumTag(const TidalAlbum &album, std::string_view artist_id={}) noexcept
{
	TagBuilder b;
	b.AddItem(TAG_ARTIST, album.artist.name);
	b.AddItem(TAG_ALBUM_ARTIST, album.artist.name);
	b.AddItem(TAG_ALBUM, album.title);
	if (!album.date.empty())
		b.AddItem(TAG_DATE, album.date);

	/* like ParseTidalTrack(), ignore "metadata_to_use" */
	b.AddItemUnchecked(TAG_COMMENT,
			   album.hires ? "TIDAL HI-RES"sv : "TIDAL"sv);
	b.AddItemUnchecked(TAG_TIDAL_ALBUMID, album.id);
	if (!album.artist.id.empty())
		b.AddItemUnchecked(TAG_TIDAL_ARTISTID, album.artist.id);
	if (!artist_id.empty() && artist_id != album.artist.id)
		b.AddItemUnchecked(TAG_TIDAL_ARTISTID, artist_id);

	return b.Commit();
}

RecursiveMap<std::string>
TidalDatabase::CollectUniqueTags(const DatabaseSelection &selection,
				 std::span<const TagType> tag_types) const
{
	if (!mounted)
		return DoCollectUniqueTags(selection, tag_types);

	try {
		return DoCollectUniqueTags(selection, tag_types);
	} catch (const OperationPending &) {
		throw;
	} catch (...) {
		LogError(std::current_exception(), "Tidal is not available");
		return {};
	}
}

RecursiveMap<std::string>
TidalDatabase::DoCollectUniqueTags(const DatabaseSelection &selection,
				   std::span<const TagType> tag_types) const
{
	const auto *const filter = selection.filter;
	const bool filtered = filter != nullptr && !filter->IsEmpty();

	if (!selection.uri.empty() ||
	    !std::all_of(tag_types.begin(), tag_types.end(), IsAlbumTag) ||
	    (filtered && !IsAlbumFilter(*filter)))
		return ::CollectUniqueTags(*this, selection, tag_types);

	/* fast path: the album metadata is enough */

	RecursiveMap<std::string> result;
	std::vector<TidalAlbum> albums;
	std::string_view artist_id;

	if (filtered) {
		const TidalQuery query{*filter};
		if (query.impossible)
			return result;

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

		if (std::all_of(tag_types.begin(), tag_types.end(), [](TagType type){
			return IsArtistTag(type) || type == TAG_TIDAL_ARTISTID ||
				type == TAG_QOBUZ_ARTISTID;
		}))
			for (const auto &i : catalog.GetFavoriteArtists()) {
				TagBuilder b;
				b.AddItem(TAG_ARTIST, i.name);
				b.AddItemUnchecked(TAG_TIDAL_ARTISTID, i.id);
				::CollectUniqueTags(result, b.Commit(), tag_types);
			}
	}

	for (const auto &i : albums) {
		const auto tag = MakeAlbumTag(i, artist_id);
		if (MatchTidalSong(filter, LightSong{"", tag}))
			::CollectUniqueTags(result, tag, tag_types);
	}

	return result;
}

const DatabasePlugin tidal_db_plugin = {
	"tidal",
	DatabasePlugin::FLAG_MAIN_THREAD_ONLY,
	TidalDatabase::Create,
};

DatabasePtr
CreateMountedTidalDatabase(EventLoop &event_loop, DatabaseListener &listener,
			   std::string_view mount_point)
{
	return std::make_unique<TidalDatabase>(event_loop, listener, true,
					       mount_point);
}

void
PrefetchTidalDatabase(const Database &db, const DatabaseSelection &selection)
{
	static_cast<const TidalDatabase &>(db).Prefetch(selection, true);
}

bool
IsTidalTrack(std::string_view uri) noexcept
{
	return global_tidal_database != nullptr &&
		!ParseTidalTrackUri(uri).empty();
}

std::string_view
ReadTidalCover(std::string_view uri)
{
	return global_tidal_database->GetCatalog().GetCover(ParseTidalTrackUri(uri));
}

TidalCatalog *
GetTidalCatalog() noexcept
{
	return global_tidal_database != nullptr
		? &global_tidal_database->GetCatalog()
		: nullptr;
}

TidalItemId
ResolveTidalDirectory(std::string_view uri)
{
	if (global_tidal_database == nullptr)
		ThrowNotFound("No Tidal database");

	return global_tidal_database->Resolve(uri);
}

bool
IsTidalPlaylist(std::string_view name) noexcept
{
	return global_tidal_database != nullptr && IsTidalPlaylistName(name);
}
