// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#include "config.h"
#include "SimpleDatabasePlugin.hxx"
#include "PrefixedLightSong.hxx"
#include "Mount.hxx"
#include "db/DatabasePlugin.hxx"
#include "db/plugins/tidal/TidalDatabasePlugin.hxx"
#include "db/plugins/qobuz/QobuzDatabasePlugin.hxx"
#include "event/PendingOperation.hxx"
#include "db/Selection.hxx"
#include "song/Filter.hxx"
#include "db/Helpers.hxx"
#include "db/Stats.hxx"
#include "db/UniqueTags.hxx"
#include "db/VHelper.hxx"
#include "db/LightDirectory.hxx"
#include "Directory.hxx"
#include "Song.hxx"
#include "DatabaseSave.hxx"
#include "db/DatabaseLock.hxx"
#include "db/DatabaseError.hxx"
#include "lib/fmt/PathFormatter.hxx"
#include "lib/zlib/AutoGunzipFileLineReader.hxx"
#include "io/BufferedOutputStream.hxx"
#include "io/FileOutputStream.hxx"
#include "fs/FileInfo.hxx"
#include "fs/Traits.hxx"
#include "input/Features.h" // for ENABLE_TIDAL, ENABLE_QOBUZ
#include "config/Block.hxx"
#include "fs/FileSystem.hxx"
#include "lib/fmt/SystemError.hxx"
#include "util/CharUtil.hxx"
#include "util/Domain.hxx"
#include "util/RecursiveMap.hxx"
#include "Log.hxx"

#ifdef ENABLE_ZLIB
#include "lib/zlib/GzipOutputStream.hxx"
#endif

#include <cerrno>
#include <memory>

static constexpr Domain simple_db_domain("simple_db");

inline SimpleDatabase::SimpleDatabase(EventLoop &_main_event_loop,
				      const ConfigBlock &block,
				      DatabaseListener &_listener)
	:Database(simple_db_plugin),
	 path(block.GetPath("path")),
	 cache_path(block.GetPath("cache_directory")),
#ifdef ENABLE_ZLIB
	 compress(block.GetBlockValue("compress", true)),
#endif
	 hide_playlist_targets(block.GetBlockValue("hide_playlist_targets", true)),
	 tidal_directory(block.GetBlockValue("tidal_directory", "")),
	 qobuz_directory(block.GetBlockValue("qobuz_directory", "")),
	 main_event_loop(&_main_event_loop),
	 listener(&_listener)
{
	if (!tidal_directory.empty() &&
	    !PathTraitsUTF8::IsValidFilename(tidal_directory))
		throw std::runtime_error("Bad \"tidal_directory\" setting");

	if (!qobuz_directory.empty() &&
	    !PathTraitsUTF8::IsValidFilename(qobuz_directory))
		throw std::runtime_error("Bad \"qobuz_directory\" setting");

	if (!qobuz_directory.empty() && qobuz_directory == tidal_directory)
		throw std::runtime_error("\"qobuz_directory\" and \"tidal_directory\" must be different");

	if (path.IsNull())
		throw std::runtime_error("No \"path\" parameter specified");

	path_utf8 = path.ToUTF8();
}

inline
SimpleDatabase::SimpleDatabase(AllocatedPath &&_path,
#ifndef ENABLE_ZLIB
			       [[maybe_unused]]
#endif
			       bool _compress,
			       bool _hide_playlist_targets) noexcept
	:Database(simple_db_plugin),
	 path(std::move(_path)),
	 path_utf8(path.ToUTF8()),
	 cache_path(nullptr),
#ifdef ENABLE_ZLIB
	 compress(_compress),
#endif
	 hide_playlist_targets(_hide_playlist_targets)
{
}

DatabasePtr
SimpleDatabase::Create(EventLoop &main_event_loop, EventLoop &,
		       DatabaseListener &listener,
		       const ConfigBlock &block)
{
	return std::make_unique<SimpleDatabase>(main_event_loop, block,
						listener);
}

void
SimpleDatabase::Check() const
{
	assert(!path.IsNull());

	/* Check if the file exists */
	if (!PathExists(path)) {
		/* If the file doesn't exist, we can't check if we can write
		 * it, so we are going to try to get the directory path, and
		 * see if we can write a file in that */
		const auto dirPath = path.GetDirectoryName();

		/* Check that the parent part of the path is a directory */
		FileInfo fi;

		try {
			fi = FileInfo(dirPath);
		} catch (...) {
			std::throw_with_nested(std::runtime_error("On parent directory of db file"));
		}

		if (!fi.IsDirectory())
			throw std::runtime_error("Couldn't create db file \"" +
						 path_utf8 + "\" because the "
						 "parent path is not a directory");

#ifndef _WIN32
		/* Check if we can write to the directory */
		if (!CheckAccess(dirPath, X_OK | W_OK))
			throw FmtErrno("Can't create db file in {:?}", dirPath);
#endif

		return;
	}

	/* Path exists, now check if it's a regular file */
	const FileInfo fi(path);

	if (!fi.IsRegular())
		throw std::runtime_error("db file \"" + path_utf8 + "\" is not a regular file");

#ifndef _WIN32
	/* And check that we can write to it */
	if (!CheckAccess(path, R_OK | W_OK))
		throw FmtErrno("Can't open db file {:?} for reading/writing",
			       path);
#endif
}

void
SimpleDatabase::Load()
{
	assert(!path.IsNull());
	assert(root != nullptr);

	AutoGunzipFileLineReader file{path};

	LogDebug(simple_db_domain, "reading DB");

	db_load_internal(file, *root);

	FileInfo fi;
	if (GetFileInfo(path, fi))
		mtime = fi.GetModificationTime();
}

void
SimpleDatabase::Open()
{
	assert(prefixed_light_song == nullptr);

	root = Directory::NewRoot();
	mtime = std::chrono::system_clock::time_point::min();

#ifndef NDEBUG
	borrowed_song_count = 0;
#endif

	try {
		Load();
	} catch (...) {
		LogError(std::current_exception());

		delete root;

		Check();

		root = Directory::NewRoot();
	}

	if (!tidal_directory.empty()) {
		try {
			MountTidal();
		} catch (...) {
			delete root;
			throw;
		}
	}

	if (!qobuz_directory.empty()) {
		try {
			MountQobuz();
		} catch (...) {
			delete root;
			throw;
		}
	}
}

void
SimpleDatabase::MountQobuz()
{
#ifdef ENABLE_QOBUZ
	auto db = CreateMountedQobuzDatabase(*main_event_loop, *listener,
					     qobuz_directory);
	db->Open();
	Mount(qobuz_directory.c_str(), std::move(db));
#else
	throw std::runtime_error("Qobuz support is disabled");
#endif
}

void
SimpleDatabase::MountTidal()
{
#ifdef ENABLE_TIDAL
	auto db = CreateMountedTidalDatabase(*main_event_loop, *listener,
					     tidal_directory);
	db->Open();
	Mount(tidal_directory.c_str(), std::move(db));
#else
	throw std::runtime_error("Tidal support is disabled");
#endif
}

std::vector<Database *>
SimpleDatabase::LockGetMounts() const noexcept
{
	const ScopeDatabaseLock protect;

	std::vector<Database *> result;
	for (const auto &child : root->children)
		if (child.IsMount())
			result.push_back(child.mounted_database.get());
	return result;
}

void
SimpleDatabase::UpdateForeignMounts(bool discard)
{
	for (auto *db : LockGetMounts())
		if (dynamic_cast<SimpleDatabase *>(db) == nullptr)
			db->Update("", discard);
}

void
SimpleDatabase::Close() noexcept
{
	assert(root != nullptr);
	assert(prefixed_light_song == nullptr);
	assert(borrowed_song_count == 0);

	delete root;
}

const LightSong *
SimpleDatabase::GetSong(std::string_view uri) const
{
	assert(root != nullptr);
	assert(prefixed_light_song == nullptr);
	assert(borrowed_song_count == 0);

	ScopeDatabaseLock protect;

	auto r = root->LookupDirectory(uri);

	if (r.directory->IsMount()) {
		/* pass the request to the mounted database */
		protect.unlock();

		const LightSong *song =
			r.directory->mounted_database->GetSong(r.rest);
		if (song == nullptr)
			return nullptr;

		prefixed_light_song =
			new PrefixedLightSong(*song, r.uri);
		r.directory->mounted_database->ReturnSong(song);
		return prefixed_light_song;
	}

	if (r.rest.empty())
		/* it's a directory */
		throw DatabaseError(DatabaseErrorCode::NOT_FOUND,
				    "No such song");

	if (r.rest.find('/') != std::string_view::npos)
		/* refers to a URI "below" the actual song */
		throw DatabaseError(DatabaseErrorCode::NOT_FOUND,
				    "No such song");

	const Song *song = r.directory->FindSong(r.rest);
	if (song == nullptr)
		throw DatabaseError(DatabaseErrorCode::NOT_FOUND,
				    "No such song");

	exported_song.Construct(song->Export());
	protect.unlock();

#ifndef NDEBUG
	++borrowed_song_count;
#endif

	return &exported_song.Get();
}

void
SimpleDatabase::ReturnSong([[maybe_unused]] const LightSong *song) const noexcept
{
	assert(song != nullptr);
	assert(song == prefixed_light_song || song == &exported_song.Get());

	if (prefixed_light_song != nullptr) {
		delete prefixed_light_song;
		prefixed_light_song = nullptr;
	} else {
#ifndef NDEBUG
		assert(borrowed_song_count > 0);
		--borrowed_song_count;
#endif

		exported_song.Destruct();
	}
}

[[gnu::const]]
static DatabaseSelection
CheckSelection(DatabaseSelection selection) noexcept
{
	selection.uri.clear();
	selection.filter = nullptr;
	return selection;
}

void
SimpleDatabase::PrefetchTidal(const DatabaseSelection &selection,
			      bool want_songs) const
{
#ifndef ENABLE_TIDAL
	(void)selection;
	(void)want_songs;
#else
	if (!ScopeAllowPending::IsAllowed() || tidal_directory.empty() ||
	    !selection.uri.empty() || !selection.recursive || !want_songs)
		return;

	const Database *db;

	{
		const ScopeDatabaseLock protect;
		const auto *directory = root->FindChild(tidal_directory);
		if (directory == nullptr || !directory->IsMount())
			return;

		db = directory->mounted_database.get();
	}

	/* like WalkMount() */
	SongFilter filter;
	if (selection.filter != nullptr)
		filter = selection.filter->WithoutBasePrefix(tidal_directory);

	PrefetchTidalDatabase(*db, DatabaseSelection{"", true, selection.filter != nullptr ? &filter : nullptr});
#endif
}

void
SimpleDatabase::PrefetchQobuz(const DatabaseSelection &selection,
			      bool want_songs) const
{
#ifndef ENABLE_QOBUZ
	(void)selection;
	(void)want_songs;
#else
	if (!ScopeAllowPending::IsAllowed() || qobuz_directory.empty() ||
	    !selection.uri.empty() || !selection.recursive || !want_songs)
		return;

	const Database *db;

	{
		const ScopeDatabaseLock protect;
		const auto *directory = root->FindChild(qobuz_directory);
		if (directory == nullptr || !directory->IsMount())
			return;

		db = directory->mounted_database.get();
	}

	/* like WalkMount() */
	SongFilter filter;
	if (selection.filter != nullptr)
		filter = selection.filter->WithoutBasePrefix(qobuz_directory);

	PrefetchQobuzDatabase(*db, DatabaseSelection{"", true, selection.filter != nullptr ? &filter : nullptr});
#endif
}

void
SimpleDatabase::Visit(const DatabaseSelection &selection,
		      VisitDirectory visit_directory,
		      VisitSong visit_song,
		      VisitPlaylist visit_playlist) const
{
	/* must be done before the visitor is called for the first
	   (local) song */
	PrefetchTidal(selection, !!visit_song);
	PrefetchQobuz(selection, !!visit_song);

	ScopeDatabaseLock protect;

	auto r = root->LookupDirectory(selection.uri);

	if (r.directory->IsMount()) {
		/* pass the request and the remaining uri to the mounted database */
		protect.unlock();

		WalkMount(r.uri, *(r.directory->mounted_database),
			  r.rest,
			  selection,
			  visit_directory, visit_song, visit_playlist);

		return;
	}

	/* once the visitor has been called, this method must not be
	   interrupted */
	const ScopeAllowPending no_pending{false};

	DatabaseVisitorHelper helper(CheckSelection(selection), visit_song);

	if (r.rest.data() == nullptr) {
		/* it's a directory */

		if (selection.recursive && visit_directory)
			visit_directory(r.directory->Export());

		r.directory->Walk(selection.recursive, selection.filter,
				  hide_playlist_targets, true,
				  visit_directory, visit_song,
				  visit_playlist);
		helper.Commit();
		return;
	}

	if (r.rest.find('/') == std::string_view::npos) {
		if (visit_song) {
			const Song *song = r.directory->FindSong(r.rest);
			if (song != nullptr) {
				const auto song2 = song->Export();
				if (selection.Match(song2))
					visit_song(song2);

				helper.Commit();
				return;
			}
		}
	}

	throw DatabaseError(DatabaseErrorCode::NOT_FOUND,
			    "No such directory");
}

static void
Merge(RecursiveMap<std::string> &dest,
      RecursiveMap<std::string> &&src) noexcept
{
	for (auto &[key, value] : src)
		Merge(dest[key], std::move(value));
}

RecursiveMap<std::string>
SimpleDatabase::CollectUniqueTags(const DatabaseSelection &selection,
				  std::span<const TagType> tag_types) const
{
	if ((tidal_directory.empty() && qobuz_directory.empty()) ||
	    !selection.uri.empty() || !selection.recursive)
		return ::CollectUniqueTags(*this, selection, tag_types);

	/* let each mounted database use its own implementation, which
	   may be a lot faster than visiting all songs */

	RecursiveMap<std::string> result;

	/* do this first, because it may throw OperationPending */
	for (const auto *db : LockGetMounts())
		Merge(result, db->CollectUniqueTags(selection, tag_types));

	{
		const ScopeDatabaseLock protect;
		root->Walk(true, selection.filter,
			   hide_playlist_targets, false,
			   {},
			   [&result, tag_types](const LightSong &song){
				   ::CollectUniqueTags(result, song.tag,
						       tag_types);
			   }, {});
	}

	return result;
}

DatabaseStats
SimpleDatabase::GetStats(const DatabaseSelection &selection) const
{
	return ::GetStats(*this, selection);
}

void
SimpleDatabase::Save()
{
	{
		const ScopeDatabaseLock protect;

		LogDebug(simple_db_domain, "removing empty directories from DB");
		root->PruneEmpty();

		LogDebug(simple_db_domain, "sorting DB");
		root->Sort();
	}

	LogDebug(simple_db_domain, "writing DB");

	FileOutputStream fos(path);

	OutputStream *os = &fos;

#ifdef ENABLE_ZLIB
	std::unique_ptr<GzipOutputStream> gzip;
	if (compress) {
		gzip = std::make_unique<GzipOutputStream>(*os);
		os = gzip.get();
	}
#endif

	BufferedOutputStream bos(*os);

	db_save_internal(bos, *root);

	bos.Flush();

#ifdef ENABLE_ZLIB
	if (gzip != nullptr) {
		gzip->Finish();
		gzip.reset();
	}
#endif

	fos.Commit();

	FileInfo fi;
	if (GetFileInfo(path, fi))
		mtime = fi.GetModificationTime();
}

void
SimpleDatabase::Mount(const char *uri, DatabasePtr db)
{
#if !CLANG_CHECK_VERSION(3,6)
	/* disabled on clang due to -Wtautological-pointer-compare */
	assert(uri != nullptr);
#endif
	assert(db != nullptr);
	assert(*uri != 0);

	ScopeDatabaseLock protect;

	auto r = root->LookupDirectory(uri);
	if (r.rest.data() == nullptr)
		throw DatabaseError(DatabaseErrorCode::CONFLICT,
				    "Already exists");

	if (r.rest.find('/') != std::string_view::npos)
		throw DatabaseError(DatabaseErrorCode::NOT_FOUND,
				    "Parent not found");

	Directory *mnt = r.directory->CreateChild(r.rest);
	mnt->mounted_database = std::move(db);
}

static constexpr bool
IsSafeChar(char ch)
{
	return IsAlphaNumericASCII(ch) || ch == '-' || ch == '_' || ch == '%';
}

static constexpr bool
IsUnsafeChar(char ch)
{
	return !IsSafeChar(ch);
}

bool
SimpleDatabase::Mount(const char *local_uri, const char *storage_uri)
{
	if (cache_path.IsNull())
		throw DatabaseError(DatabaseErrorCode::NOT_FOUND,
				    "No 'cache_directory' configured");

	std::string name(storage_uri);
	std::replace_if(name.begin(), name.end(), IsUnsafeChar, '_');

	const auto name_fs = AllocatedPath::FromUTF8Throw(name);

#ifndef ENABLE_ZLIB
	constexpr bool compress = false;
#endif
	auto db = std::make_unique<SimpleDatabase>(cache_path / name_fs,
						   compress, hide_playlist_targets);
	db->Open();

	bool exists = db->FileExists();

	Mount(local_uri, std::move(db));

	return exists;
}

inline DatabasePtr
SimpleDatabase::LockUmountSteal(const char *uri) noexcept
{
	ScopeDatabaseLock protect;

	auto r = root->LookupDirectory(uri);
	if (r.rest.data() != nullptr || !r.directory->IsMount())
		return nullptr;

	if (dynamic_cast<const SimpleDatabase *>(r.directory->mounted_database.get()) == nullptr)
		/* not mounted by Mount(local_uri, storage_uri), but
		   by the configuration */
		return nullptr;

	auto db = std::move(r.directory->mounted_database);
	r.directory->Delete();

	return db;
}

bool
SimpleDatabase::Unmount(const char *uri) noexcept
{
	auto db = LockUmountSteal(uri);
	if (db == nullptr)
		return false;

	db->Close();
	return true;
}

constexpr DatabasePlugin simple_db_plugin = {
	"simple",
	DatabasePlugin::FLAG_REQUIRE_STORAGE,
	SimpleDatabase::Create,
};
