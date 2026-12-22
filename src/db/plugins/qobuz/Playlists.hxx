// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#pragma once

/* nothing in this class is specific to Tidal */
#include "db/plugins/tidal/PlaylistEdit.hxx"

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

struct QobuzTrack;
class QobuzCatalog;

/**
 * Invoked in the main thread after a playlist or the favorites were
 * (or may have been) modified.
 */
using QobuzPlaylistModified = std::function<void()>;

/*
 * The user's Qobuz playlists are available as MPD "stored playlists".
 * Their names begin with "Qobuz: ".  Additionally, "Qobuz Favorites"
 * contains the user's favorite tracks.
 *
 * All functions must be called in the main thread and may throw
 * #OperationPending.  Those which modify something always do that: the
 * operation sends the modification to Qobuz.
 */

/**
 * Does this name refer to a Qobuz playlist (which may not exist)?
 */
[[gnu::pure]]
bool
IsQobuzPlaylistName(std::string_view name) noexcept;

std::vector<std::string>
ListQobuzPlaylists(QobuzCatalog &catalog);

std::vector<QobuzTrack>
LoadQobuzPlaylist(QobuzCatalog &catalog, std::string_view name);

void
RenameQobuzPlaylist(QobuzCatalog &catalog,
		    std::string_view from, std::string_view to,
		    QobuzPlaylistModified &&modified);

/**
 * Delete a playlist, but only if it is empty.  Clients often implement
 * "overwrite" by deleting the old playlist first; if saving the new one
 * then failed, the old contents would be lost.
 */
void
DeleteQobuzPlaylist(QobuzCatalog &catalog, std::string_view name,
		    QobuzPlaylistModified &&modified);

/**
 * Collects modifications of one playlist.  Nothing is sent to Qobuz
 * before Commit() is called.
 */
class QobuzPlaylistSession {
	QobuzCatalog &catalog;

	const std::string name;

	/**
	 * The id of the playlist or empty if it does not yet exist.
	 */
	const std::string id;

	/**
	 * What Qobuz calls the original items: the ids of the entries
	 * of the playlist, or the ids of the tracks if this is
	 * #is_favorites.
	 */
	const std::vector<std::string> original;

	TidalPlaylistEdit edit;

	const bool is_favorites;

	QobuzPlaylistSession(QobuzCatalog &_catalog, std::string_view _name,
			     std::string &&_id,
			     std::vector<std::string> &&_original,
			     std::vector<TidalPlaylistEdit::Item> &&items,
			     bool _is_favorites) noexcept;

public:
	enum class Mode {
		/** the playlist must exist */
		EXISTING,

		/** the playlist must not exist */
		NEW,

		/** create the playlist if it does not exist */
		ANY,
	};

	/**
	 * Throws on error, e.g. if the playlist can not be modified by
	 * the user.
	 */
	static std::unique_ptr<QobuzPlaylistSession> Open(QobuzCatalog &catalog,
							  std::string_view name,
							  Mode mode);

	const std::string &GetName() const noexcept {
		return name;
	}

	void Append(std::span<const std::string> track_ids);
	void Insert(std::size_t position, std::span<const std::string> track_ids);
	void Remove(std::size_t start, std::size_t end);
	void Move(std::size_t start, std::size_t end, std::size_t to);
	void Clear();

	std::size_t size() const noexcept {
		return edit.size();
	}

	/**
	 * Throws #OperationPending unless there is nothing to do.
	 */
	void Commit(QobuzPlaylistModified &&modified);
};

/**
 * The kinds of things which can be favorites of the user.
 */
enum class QobuzFavoriteType {
	ALBUM,
	ARTIST,
	TRACK,
};

/**
 * Parse "album", "artist" or "track".
 */
[[gnu::pure]]
std::optional<QobuzFavoriteType>
ParseQobuzFavoriteType(std::string_view s) noexcept;

/**
 * The request which adds something to the favorites of the user or
 * removes it.
 *
 * @param ids the ids of the albums, artists or tracks; they must have
 * been checked with IsQobuzId()
 */
std::string
MakeQobuzFavoriteRequest(QobuzFavoriteType type,
			 std::span<const std::string> ids, bool add) noexcept;

/**
 * The ids of all favorites of this type.
 */
std::vector<std::string>
ListQobuzFavorites(QobuzCatalog &catalog, QobuzFavoriteType type);

/**
 * Add something to the favorites of the user or remove it.  Qobuz
 * does not mind if this changes nothing.
 */
[[noreturn]]
void
SetQobuzFavorite(QobuzCatalog &catalog, QobuzFavoriteType type,
		 std::string_view id, bool add,
		 QobuzPlaylistModified &&modified);
