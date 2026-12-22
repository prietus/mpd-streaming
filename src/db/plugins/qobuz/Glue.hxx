// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#pragma once

#include "Info.hxx"

#include <string>
#include <string_view>

class QobuzCatalog;

/**
 * Identifies something in Qobuz which is shown as a directory.
 */
struct QobuzItemId {
	enum class Type {
		ALBUM,
		ARTIST,
		PLAYLIST,
	};

	Type type;

	std::string id;
};

/**
 * Functions for command handlers which need features of Qobuz that are
 * not part of the #Database interface.  They refer to the "qobuz"
 * database, no matter whether it is mounted inside another one.
 *
 * They must be called in the main thread, and they throw
 * #OperationPending instead of blocking if #ScopeAllowPending allows
 * it.
 */

/**
 * @return nullptr if the "qobuz" database is not enabled
 */
[[gnu::pure]]
QobuzCatalog *
GetQobuzCatalog() noexcept;

/**
 * Determine what a directory of the database is in Qobuz.
 *
 * Throws #DatabaseError if it is not an album, artist or playlist.
 *
 * @param uri a URI in the database of MPD, i.e. it includes the name
 * of the directory in which the "qobuz" database is mounted
 */
QobuzItemId
ResolveQobuzDirectory(std::string_view uri);

/**
 * Is this the name of a stored playlist which is managed by Qobuz, and
 * is the "qobuz" database enabled?
 */
[[gnu::pure]]
bool
IsQobuzPlaylist(std::string_view name) noexcept;

/**
 * Is this the URI of a Qobuz track, and is the "qobuz" database
 * enabled?
 */
[[gnu::pure]]
bool
IsQobuzTrack(std::string_view uri) noexcept;

/**
 * Returns the cover (a JPEG image) of the album of the given track or
 * an empty string if there is none.  The returned string is valid
 * until the next call of any function of the "qobuz" database.
 *
 * @param uri a URI accepted by IsQobuzTrack()
 */
std::string_view
ReadQobuzCover(std::string_view uri);

/**
 * Is the "qobuz" database enabled?
 */
[[gnu::pure]]
bool
IsQobuzDatabaseEnabled() noexcept;

/**
 * Returns what Qobuz knows about an album, an artist or a track.
 * May be called only if IsQobuzDatabaseEnabled().
 */
QobuzInfo
ReadQobuzInfo(QobuzInfoType type, std::string_view id);
