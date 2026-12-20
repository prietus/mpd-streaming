// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#pragma once

#include "Info.hxx"
#include "PlaylistEdit.hxx"
#include "tag/Tag.hxx"

#include <nlohmann/json_fwd.hpp>

#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

class EventLoop;
class TidalResponseCache;

struct TidalArtist {
	std::string id, name;
};

struct TidalAlbum {
	std::string id, title;

	/**
	 * The main artist.
	 */
	TidalArtist artist;

	/**
	 * The release date (YYYY-MM-DD) or empty if unknown.
	 */
	std::string date;

	/**
	 * Is there a version with more than CD quality?
	 */
	bool hires = false;
};

/**
 * A playlist or a mix.
 */
struct TidalPlaylist {
	std::string id, title;

	/**
	 * Was this playlist created by the user, i.e. can it be
	 * modified?
	 */
	bool own = false;
};

struct TidalTrack {
	std::string uri;
	Tag tag;
};

/**
 * A titled list on one of Tidal's pages (e.g. "Explore").
 */
struct TidalPageModule {
	enum class Type {
		ALBUMS,
		ARTISTS,
		PLAYLISTS,

		/**
		 * Mixes; they are stored in #playlists, unless the
		 * type of the module is #MIXED.
		 */
		MIXES,

		TRACKS,

		/**
		 * Links to other pages; they are stored in #playlists,
		 * and the "id" is the API path of the page.
		 */
		LINKS,

		/**
		 * Items of several kinds; #order tells their order.
		 */
		MIXED,
	};

	/**
	 * Refers to an item of a #MIXED module.
	 */
	struct Entry {
		/**
		 * The kind of this item, which tells the list it is
		 * in; never #TRACKS, #LINKS or #MIXED.
		 */
		Type type;

		/**
		 * The index in that list.
		 */
		std::size_t index;
	};

	Type type;

	/**
	 * May be empty.
	 */
	std::string title;

	std::vector<TidalAlbum> albums;
	std::vector<TidalArtist> artists;
	std::vector<TidalPlaylist> playlists;
	std::vector<TidalTrack> tracks;

	/**
	 * Only in a #MIXED module.
	 */
	std::vector<TidalPlaylist> mixes;

	/**
	 * Only in a #MIXED module: all items except the tracks.
	 */
	std::vector<Entry> order;

	/**
	 * Does each item of the list tell its kind?  Then the
	 * complete list may contain other kinds than its beginning.
	 */
	bool typed = false;

	/**
	 * The API paths of the complete lists.
	 */
	std::vector<std::string> data_paths;

	/**
	 * The API path (and query) of the complete list of a module
	 * of the "home" page, or empty.
	 */
	std::string view_all;

	/**
	 * Is the above only the beginning of the list?  See
	 * TidalCatalog::CompletePageModule().
	 */
	bool incomplete = false;
};

struct TidalPage {
	std::vector<TidalPageModule> modules;
};

/**
 * Is this a path of a page which can be inserted into a URL?
 */
[[gnu::pure]]
bool
IsValidTidalPagePath(std::string_view path) noexcept;

/**
 * Parse a page from the Tidal API, see TidalCatalog::GetPage().
 *
 * Throws on error.
 */
TidalPage
ParseTidalPage(const nlohmann::json &j);

/**
 * Parse the "home" page, which has a format of its own, see
 * TidalCatalog::GetHome().
 *
 * Throws on error.
 */
TidalPage
ParseTidalHome(const nlohmann::json &j);

/**
 * Parse the user's favorite mixes, see
 * TidalCatalog::GetFavoriteMixes().
 *
 * @param cursor is set to the cursor of the next page, or cleared if
 * this is the last one
 */
std::vector<TidalPlaylist>
ParseTidalFavoriteMixes(const nlohmann::json &j, std::string &cursor);

/**
 * The contents of a playlist, with everything needed to modify it.
 */
struct TidalPlaylistContents {
	/**
	 * Identifies this version of the playlist.
	 */
	std::string etag;

	std::vector<TidalPlaylistEdit::Item> items;
};

/**
 * Provides access to the Tidal catalog and to the user's collection.
 * All methods block until the server has responded, but responses are
 * cached.  If #ScopeAllowPending allows it, they throw
 * #OperationPending instead of blocking.
 *
 * This class is not thread-safe.  Unless otherwise noted, all methods
 * throw on error.
 */
class TidalCatalog {
	/**
	 * By default, do not load more than this number of items from
	 * one list.
	 */
	static constexpr std::size_t MAX_ITEMS = 10000;

	/**
	 * The default number of items per request.
	 */
	static constexpr std::size_t PAGE_SIZE = 100;

	EventLoop &event_loop;

	const std::shared_ptr<TidalResponseCache> cache;

	/**
	 * A separate cache, so images do not evict everything else.
	 */
	const std::shared_ptr<TidalResponseCache> image_cache;

public:
	/**
	 * @param _event_loop the main #EventLoop
	 */
	explicit TidalCatalog(EventLoop &_event_loop) noexcept;

	~TidalCatalog() noexcept;

	/**
	 * Discard all cached responses.
	 */
	void Clear() noexcept;

	std::vector<TidalAlbum> GetFavoriteAlbums();
	std::vector<TidalArtist> GetFavoriteArtists();

	/**
	 * Returns both the user's own playlists and the favorite
	 * ones.
	 */
	std::vector<TidalPlaylist> GetPlaylists();

	std::vector<TidalTrack> GetFavoriteTracks();

	std::vector<TidalAlbum> GetArtistAlbums(std::string_view artist_id);
	std::vector<TidalAlbum> GetArtistSingles(std::string_view artist_id);
	std::vector<TidalTrack> GetArtistTopTracks(std::string_view artist_id);

	/**
	 * Returns an automatically generated list of songs by this
	 * artist and similar ones.
	 */
	std::vector<TidalTrack> GetArtistRadio(std::string_view artist_id);

	std::vector<TidalArtist> GetSimilarArtists(std::string_view artist_id);

	/**
	 * Returns an automatically generated list of songs similar to
	 * the given one.
	 */
	std::vector<TidalTrack> GetTrackRadio(std::string_view track_id);

	std::vector<TidalTrack> GetPlaylistTracks(std::string_view playlist_id);

	/**
	 * Like GetPlaylistTracks(), but includes invisible items.
	 * Throws if the list is incomplete.
	 */
	TidalPlaylistContents GetPlaylistContents(std::string_view playlist_id);

	std::string GetPlaylistDescription(std::string_view playlist_id);

	/**
	 * Returns the mixes which Tidal has generated for the user.
	 */
	std::vector<TidalPlaylist> GetMixes();

	std::vector<TidalTrack> GetMixTracks(std::string_view mix_id);

	/**
	 * Returns new albums of the user's favorite artists, newest
	 * first.
	 */
	std::vector<TidalAlbum> GetNewReleases();

	/**
	 * Returns the tracks of all specified albums.  Albums which
	 * fail to load are skipped, unless all of them fail.
	 */
	std::vector<TidalTrack> GetAlbumTracks(std::span<const TidalAlbum> albums);

	/**
	 * Load one of Tidal's pages, e.g. "pages/explore".  Modules
	 * with the same title are merged, and those which MPD can't
	 * use (e.g. videos) are omitted.
	 *
	 * @param api_path the path as it appears in links to pages
	 */
	TidalPage GetPage(std::string_view api_path);

	/**
	 * Load the "home" page with recommendations for the user.  If
	 * it is not available, the page with the same name which is
	 * the same for all users is returned instead.
	 */
	TidalPage GetHome();

	/**
	 * Load the rest of the items if the module is incomplete.
	 */
	void CompletePageModule(TidalPageModule &module);

	/**
	 * The mixes and radios which the user has saved.
	 */
	std::vector<TidalPlaylist> GetFavoriteMixes();

	/**
	 * Look up an album by its numeric id.
	 */
	TidalAlbum GetAlbum(std::string_view album_id);

	std::vector<TidalArtist> SearchArtists(std::string_view query);
	std::vector<TidalAlbum> SearchAlbums(std::string_view query);
	std::vector<TidalTrack> SearchTracks(std::string_view query);

	/**
	 * Look up a track by its numeric id.
	 */
	TidalTrack GetTrack(std::string_view track_id);

	/**
	 * Load the cover image of a track.
	 *
	 * @return the image data or an empty string if there is no
	 * cover; it is valid until the next method call
	 */
	std::string_view GetCover(std::string_view track_id);

	/**
	 * Returns what Tidal knows about an album, an artist or a
	 * track, or the lyrics of a track (nothing if Tidal has
	 * none).
	 *
	 * @param id an id which was accepted by IsTidalId()
	 */
	TidalInfo GetInfo(TidalInfoType type, std::string_view id);

	EventLoop &GetEventLoop() const noexcept {
		return event_loop;
	}

	const std::shared_ptr<TidalResponseCache> &GetCache() const noexcept {
		return cache;
	}

	/**
	 * Build a path for the current user.
	 */
	std::string GetUserPath(std::string_view suffix);

private:
	std::string GetCoverId(std::string_view track_id);

	/**
	 * Load an image.
	 *
	 * @param path see #TidalApiRequest
	 */
	std::string_view LoadImage(const std::string &path);

	/**
	 * Load all paths which are not cached.
	 *
	 * @return the parsed responses; failed ones are "null"
	 */
	std::vector<nlohmann::json> Load(std::span<const std::string> paths);

	nlohmann::json Load(std::string path);

	/**
	 * Load all pages of a list.
	 *
	 * @param max_items do not load more than this number of items
	 */
	std::vector<nlohmann::json> LoadItems(std::string_view path,
					      std::size_t max_items=MAX_ITEMS,
					      std::size_t page_size=PAGE_SIZE);
};
