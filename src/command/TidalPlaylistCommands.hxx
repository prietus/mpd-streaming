// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#pragma once

#include "CommandResult.hxx"

class Client;
enum class PlaylistSaveMode;
class Request;
class Response;
struct DatabaseSelection;
struct RangeArg;

/*
 * Variants of the "stored playlist" commands for playlists which are
 * managed by Tidal; call these only if IsTidalPlaylist() returns true.
 */

void
PrintTidalPlaylists(Response &r, Client &client);

/**
 * @param position insert at this position or UINT_MAX to append
 */
CommandResult
TidalPlaylistAdd(Client &client, const char *name, const char *uri,
		 unsigned position);

/**
 * Like TidalPlaylistAdd(), but add all songs found in the database.
 */
CommandResult
TidalPlaylistAdd(Client &client, const char *name,
		 const DatabaseSelection &selection, unsigned position);

CommandResult
TidalPlaylistDelete(Client &client, const char *name, RangeArg range);

CommandResult
TidalPlaylistMove(Client &client, const char *name, RangeArg from, unsigned to);

CommandResult
TidalPlaylistClear(Client &client, const char *name);

/**
 * Save the queue.
 *
 * @param mode see #PlaylistSaveMode
 */
CommandResult
TidalPlaylistSave(Client &client, const char *name, PlaylistSaveMode mode);

CommandResult
TidalPlaylistRename(Client &client, const char *from, const char *to);

CommandResult
TidalPlaylistRemove(Client &client, const char *name);

/**
 * "tidalfavorite": list or modify the favorite albums, artists, mixes
 * and tracks of the user.
 */
CommandResult
handle_tidalfavorite(Client &client, Request args, Response &r);

/**
 * "tidalid": tell what a directory is in Tidal.
 */
CommandResult
handle_tidalid(Client &client, Request args, Response &r);

/**
 * "tidalinfo": tell what Tidal knows about an album, an artist or a
 * track, or the lyrics of a track.
 */
CommandResult
handle_tidalinfo(Client &client, Request args, Response &r);
