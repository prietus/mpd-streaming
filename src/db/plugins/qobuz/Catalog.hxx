// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#pragma once

#include "Info.hxx"
#include "tag/Tag.hxx"

#include <nlohmann/json_fwd.hpp>

#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

class EventLoop;
class QobuzResponseCache;

struct QobuzArtist {
	std::string id, name;
};

struct QobuzAlbum {
	std::string id, title;

	/**
	 * The main artist.
	 */
	QobuzArtist artist;

	/**
	 * The release date (YYYY-MM-DD) or empty if unknown.
	 */
	std::string date;

	/**
	 * Is there a version with more than CD quality?
	 */
	bool hires = false;
};

struct QobuzPlaylist {
	std::string id, title;

	/**
	 * Does it belong to the user?  Only set by
	 * QobuzCatalog::GetPlaylists().
	 */
	bool own = false;
};

/**
 * One entry of a playlist.  The same track may be in a playlist more
 * than once.
 */
struct QobuzPlaylistEntry {
	/**
	 * Identifies this entry in its playlist
	 * ("playlist_track_id").
	 */
	std::string id;

	std::string track_id;

	/**
	 * Is it one of the tracks returned by
	 * QobuzCatalog::GetPlaylistTracks()?  The other ones cannot
	 * be played.
	 */
	bool visible;
};

/**
 * One of the categories into which Qobuz sorts its own playlists
 * (e.g. "Moods").  The "id" is the name of the category in the API
 * (its "slug"), which is not necessarily a valid id according to
 * IsQobuzId().
 */
using QobuzPlaylistTag = QobuzPlaylist;

struct QobuzTrack {
	std::string uri;
	Tag tag;
};

/**
 * The kinds of releases Qobuz knows for an artist.
 */
enum class QobuzReleaseType {
	ALBUM,
	LIVE,
	COMPILATION,
	SINGLE,
};

/**
 * Is this a valid id of a track, an album, an artist or a playlist,
 * which can be inserted into a URL?
 */
[[gnu::pure]]
bool
IsQobuzId(std::string_view s) noexcept;

/**
 * Extract the track id from a "qobuz://track/ID" URI.
 *
 * @return the id or an empty string if the URI is malformed
 */
[[gnu::pure]]
std::string_view
ParseQobuzTrackUri(std::string_view uri) noexcept;

/**
 * The request for the first page of the user's playlists, as
 * QobuzCatalog::GetPlaylists() sends it.
 */
std::string
MakeQobuzPlaylistsRequest() noexcept;

/**
 * Parse one page of the user's playlists.  QobuzPlaylist::own is not
 * set.
 *
 * Throws on error.
 */
std::vector<QobuzPlaylist>
ParseQobuzPlaylists(const nlohmann::json &response);

/**
 * Parse the entries in one page of a playlist: the response to
 * "playlist/get" with "extra=tracks".
 *
 * Throws on error.
 */
std::vector<QobuzPlaylistEntry>
ParseQobuzPlaylistEntries(const nlohmann::json &response);

/**
 * Provides the Qobuz catalogue and the user's collection.  Responses
 * are cached.
 *
 * All methods must be called in the main thread.  They throw on
 * error, and they throw #OperationPending instead of waiting for
 * Qobuz if #ScopeAllowPending allows it.
 */
class QobuzCatalog {
	EventLoop &event_loop;

	const std::shared_ptr<QobuzResponseCache> cache;

	/**
	 * A separate cache, so images do not evict everything else.
	 */
	const std::shared_ptr<QobuzResponseCache> image_cache;

public:
	/**
	 * @param _event_loop the main #EventLoop
	 */
	explicit QobuzCatalog(EventLoop &_event_loop) noexcept;

	~QobuzCatalog() noexcept;

	EventLoop &GetEventLoop() const noexcept {
		return event_loop;
	}

	const std::shared_ptr<QobuzResponseCache> &GetCache() const noexcept {
		return cache;
	}

	/**
	 * Discard all cached responses.
	 */
	void Clear() noexcept;

	std::vector<QobuzAlbum> GetFavoriteAlbums();
	std::vector<QobuzArtist> GetFavoriteArtists();
	std::vector<QobuzTrack> GetFavoriteTracks();

	/**
	 * Returns both the user's own playlists and the ones the user
	 * has subscribed to.
	 */
	std::vector<QobuzPlaylist> GetPlaylists();

	/**
	 * Returns the categories of the playlists made by Qobuz, in
	 * Qobuz's order.
	 */
	std::vector<QobuzPlaylistTag> GetPlaylistTags();

	/**
	 * Returns playlists made by Qobuz.
	 *
	 * @param tag the id of a #QobuzPlaylistTag; empty for the
	 * playlists of all categories
	 */
	std::vector<QobuzPlaylist> GetFeaturedPlaylists(std::string_view tag={});

	/**
	 * Returns one of Qobuz's lists of albums.
	 *
	 * @param type the name of the list in the API,
	 * e.g. "new-releases-full"
	 */
	std::vector<QobuzAlbum> GetFeaturedAlbums(std::string_view type);

	/**
	 * Returns the releases of an artist, the newest ones first.
	 */
	std::vector<QobuzAlbum> GetArtistReleases(std::string_view artist_id,
						  QobuzReleaseType type);

	/**
	 * Returns the albums of a label, the newest ones first; of a
	 * label with many albums, only those.
	 */
	std::vector<QobuzAlbum> GetLabelAlbums(std::string_view label_id);

	QobuzAlbum GetAlbum(std::string_view album_id);

	/**
	 * Returns the tracks of all given albums.  Albums which
	 * cannot be loaded are skipped, unless all of them fail.
	 */
	std::vector<QobuzTrack> GetAlbumTracks(std::span<const QobuzAlbum> albums);

	std::vector<QobuzTrack> GetPlaylistTracks(std::string_view playlist_id);

	/**
	 * Returns all entries of a playlist, including the ones which
	 * cannot be played.
	 */
	std::vector<QobuzPlaylistEntry> GetPlaylistEntries(std::string_view playlist_id);

	QobuzTrack GetTrack(std::string_view track_id);

	std::vector<QobuzTrack> SearchTracks(std::string_view text);
	std::vector<QobuzAlbum> SearchAlbums(std::string_view text);
	std::vector<QobuzArtist> SearchArtists(std::string_view text);

	/**
	 * Returns what Qobuz knows about an album, an artist or a
	 * track.
	 */
	QobuzInfo GetInfo(QobuzInfoType type, std::string_view id);

	/**
	 * Returns the cover (a JPEG image) of the album of the given
	 * track or an empty string if there is none.  The returned
	 * string is valid until the next call of any method.
	 */
	std::string_view GetCover(std::string_view track_id);

private:
	/**
	 * Returns the parsed responses of all given requests, see
	 * QobuzFetch() for the syntax.  A response which could not be
	 * loaded is "null", unless all of them fail (then the error is
	 * thrown).
	 */
	std::vector<nlohmann::json> Load(std::span<const std::string> paths);

	nlohmann::json Load(std::string path);

	/**
	 * Load all pages of a list.
	 *
	 * @param path the request without "limit" and "offset"
	 * @param key the name of the object which contains "items"
	 * and "total"
	 * @return all items
	 */
	std::vector<nlohmann::json> LoadItems(std::string_view path,
					      std::string_view key,
					      std::size_t page_size,
					      std::size_t max_items);

	std::string_view LoadImage(const std::string &url);
};
