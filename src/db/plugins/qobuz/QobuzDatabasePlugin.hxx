// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#pragma once

#include "db/Ptr.hxx"

#include <string_view>

struct DatabasePlugin;
struct DatabaseSelection;
class Database;
class EventLoop;
class DatabaseListener;

extern const DatabasePlugin qobuz_db_plugin;

/**
 * Create an instance which will be mounted inside another database.
 * If Qobuz is not available, then operations on the whole database
 * (e.g. searches) log the error instead of failing, to allow the
 * other database to be used.
 *
 * @param event_loop the main #EventLoop
 * @param mount_point the name of the directory in which the other
 * database shows this one
 */
DatabasePtr
CreateMountedQobuzDatabase(EventLoop &event_loop, DatabaseListener &listener,
			   std::string_view mount_point);

/**
 * Throw #OperationPending if visiting the selected songs needs data
 * which is not yet available (and if #ScopeAllowPending allows it).
 * This does not throw anything else.
 *
 * @param db a database created by CreateMountedQobuzDatabase()
 */
void
PrefetchQobuzDatabase(const Database &db, const DatabaseSelection &selection);
