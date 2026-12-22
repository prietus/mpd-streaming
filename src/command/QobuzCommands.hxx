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
 * managed by Qobuz; call these only if IsQobuzPlaylist() returns true.
 */

/**
 * @param position insert at this position or UINT_MAX to append
 */
CommandResult
QobuzPlaylistAdd(Client &client, const char *name, const char *uri,
		 unsigned position);

/**
 * Like QobuzPlaylistAdd(), but add all songs found in the database.
 */
CommandResult
QobuzPlaylistAdd(Client &client, const char *name,
		 const DatabaseSelection &selection, unsigned position);

CommandResult
QobuzPlaylistDelete(Client &client, const char *name, RangeArg range);

CommandResult
QobuzPlaylistMove(Client &client, const char *name, RangeArg from, unsigned to);

CommandResult
QobuzPlaylistClear(Client &client, const char *name);

/**
 * Save the queue.
 *
 * @param mode see #PlaylistSaveMode
 */
CommandResult
QobuzPlaylistSave(Client &client, const char *name, PlaylistSaveMode mode);

CommandResult
QobuzPlaylistRename(Client &client, const char *from, const char *to);

CommandResult
QobuzPlaylistRemove(Client &client, const char *name);

/**
 * "qobuzid": tell what a directory of the database is in Qobuz.
 */
CommandResult
handle_qobuzid(Client &client, Request args, Response &r);

/**
 * "qobuzfavorite": list or modify the favorite albums, artists and
 * tracks of the user.
 */
CommandResult
handle_qobuzfavorite(Client &client, Request args, Response &r);

/**
 * "qobuzinfo": tell what Qobuz knows about an album, an artist or a
 * track.
 */
CommandResult
handle_qobuzinfo(Client &client, Request args, Response &r);
