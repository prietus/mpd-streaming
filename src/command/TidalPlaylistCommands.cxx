// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#include "TidalPlaylistCommands.hxx"
#include "Request.hxx"
#include "PlaylistSave.hxx"
#include "PlaylistError.hxx"
#include "Idle.hxx"
#include "Log.hxx"
#include "client/Client.hxx"
#include "client/PendingEdit.hxx"
#include "client/Response.hxx"
#include "db/Interface.hxx"
#include "db/Selection.hxx"
#include "db/plugins/tidal/Catalog.hxx"
#include "db/plugins/tidal/Glue.hxx"
#include "db/plugins/tidal/Playlists.hxx"
#include "db/plugins/tidal/Query.hxx"
#include "event/PendingOperation.hxx"
#include "protocol/Ack.hxx"
#include "protocol/IdleFlags.hxx"
#include "protocol/RangeArg.hxx"
#include "queue/Playlist.hxx"
#include "song/DetachedSong.hxx"
#include "song/LightSong.hxx"
#include "uri/Extract.hxx"
#include "util/Tokenizer.hxx"

#include <algorithm>
#include <array>
#include <cassert>
#include <optional>
#include <string_view>

#include <limits.h> // for UINT_MAX

using std::string_view_literals::operator""sv;

static void
OnTidalPlaylistModified()
{
	idle_add(IDLE_STORED_PLAYLIST);
}

/**
 * The favorite albums and artists are directories of the database.
 */
static void
OnTidalDatabaseModified()
{
	idle_add(IDLE_DATABASE);
}

/**
 * Commands which can be combined by #TidalPlaylistPendingEdit.  The
 * first argument of all of them is the playlist name.
 */
static constexpr std::array edit_commands{
	"playlistadd"sv,
	"playlistclear"sv,
	"playlistdelete"sv,
	"playlistmove"sv,
};

namespace {

class TidalPlaylistPendingEdit final : public PendingEdit {
	const std::unique_ptr<TidalPlaylistSession> session;

	const char *command;

public:
	TidalPlaylistPendingEdit(std::unique_ptr<TidalPlaylistSession> &&_session,
				 const char *_command) noexcept
		:session(std::move(_session)), command(_command) {}

	TidalPlaylistSession &GetSession() noexcept {
		return *session;
	}

	void SetCommandName(const char *_command) noexcept {
		command = _command;
	}

	/* virtual methods from class PendingEdit */
	bool IsContinuedBy(const std::string &line) const noexcept override;

	const char *GetCommandName() const noexcept override {
		return command;
	}

	void Commit() override {
		session->Commit(OnTidalPlaylistModified);
	}
};

} // anonymous namespace

bool
TidalPlaylistPendingEdit::IsContinuedBy(const std::string &line) const noexcept
try {
	/* the Tokenizer modifies the string */
	std::string copy{line};
	Tokenizer tokenizer{copy.data()};

	const char *command = tokenizer.NextWord();
	if (command == nullptr ||
	    std::find(edit_commands.begin(), edit_commands.end(),
		      std::string_view{command}) == edit_commands.end())
		return false;

	const char *name = tokenizer.NextParam();
	return name != nullptr && session->GetName() == name;
} catch (...) {
	/* malformed command */
	return false;
}

/**
 * Open a playlist and modify it.  The change will be committed later,
 * see #PendingEdit.
 *
 * @param command the name of the MPD command
 * @param f a function which modifies the #TidalPlaylistSession; must
 * not throw #OperationPending
 */
template<typename F>
static CommandResult
Edit(Client &client, const char *command,
     std::string_view name, TidalPlaylistSession::Mode mode,
     F &&f)
{
	auto *pending = static_cast<TidalPlaylistPendingEdit *>(client.GetPendingEdit());
	if (pending != nullptr) {
		/* see PendingEdit::IsContinuedBy() */
		assert(pending->GetSession().GetName() == name);

		f(pending->GetSession());
		pending->SetCommandName(command);
		return CommandResult::OK;
	}

	auto session = TidalPlaylistSession::Open(*GetTidalCatalog(), name, mode);

	const ScopeAllowPending no_pending{false};
	f(*session);

	auto edit = std::make_unique<TidalPlaylistPendingEdit>(std::move(session),
							       command);
	client.SetPendingEdit(std::move(edit));
	return CommandResult::OK;
}

void
PrintTidalPlaylists(Response &r, Client &client)
{
	(void)client;

	for (const auto &i : ListTidalPlaylists(*GetTidalCatalog()))
		r.Fmt("playlist: {}\n", i);
}

static std::string
CheckTrackId(std::string_view uri)
{
	const auto id = ParseTidalTrackUri(uri);
	if (id.empty())
		throw PlaylistError{PlaylistResult::NO_SUCH_SONG,
			"Only songs from Tidal can be added to a Tidal playlist"};

	return std::string{id};
}

static CommandResult
Add(Client &client, std::string_view name,
    const std::vector<std::string> &ids, unsigned position)
{
	if (ids.empty())
		return CommandResult::OK;

	return Edit(client, "playlistadd", name, TidalPlaylistSession::Mode::ANY,
		    [&ids, position](auto &session){
		if (position == UINT_MAX)
			session.Append(ids);
		else if (position > session.size())
			throw PlaylistError::BadRange();
		else
			session.Insert(position, ids);
	});
}

CommandResult
TidalPlaylistAdd(Client &client, const char *name,
		 const DatabaseSelection &selection, unsigned position)
{
	std::vector<std::string> ids;
	client.GetDatabaseOrThrow().Visit(selection, [&ids](const LightSong &song){
		ids.emplace_back(CheckTrackId(song.uri));
	});

	return Add(client, name, ids, position);
}

CommandResult
TidalPlaylistAdd(Client &client, const char *name, const char *uri,
		 unsigned position)
{
	if (UriHasScheme(uri))
		return Add(client, name, {CheckTrackId(uri)}, position);

	return TidalPlaylistAdd(client, name,
				DatabaseSelection{uri, true, nullptr},
				position);
}

CommandResult
TidalPlaylistDelete(Client &client, const char *name, RangeArg range)
{
	return Edit(client, "playlistdelete", name, TidalPlaylistSession::Mode::EXISTING,
		    [range](auto &session) mutable {
		if (!range.CheckAdjustEnd(session.size()))
			throw PlaylistError::BadRange();

		session.Remove(range.start, range.end);
	});
}

CommandResult
TidalPlaylistMove(Client &client, const char *name, RangeArg from, unsigned to)
{
	return Edit(client, "playlistmove", name, TidalPlaylistSession::Mode::EXISTING,
		    [from, to](auto &session){
		if (from.end > session.size() ||
		    to > session.size() - from.Count())
			throw PlaylistError::BadRange();

		session.Move(from.start, from.end, to);
	});
}

CommandResult
TidalPlaylistClear(Client &client, const char *name)
{
	return Edit(client, "playlistclear", name, TidalPlaylistSession::Mode::EXISTING,
		    [](auto &session){ session.Clear(); });
}

CommandResult
TidalPlaylistSave(Client &client, const char *name, PlaylistSaveMode mode)
{
	const auto &queue = client.GetPlaylist().queue;

	std::vector<std::string> ids;
	ids.reserve(queue.GetLength());
	for (unsigned i = 0; i < queue.GetLength(); ++i)
		ids.emplace_back(CheckTrackId(queue.Get(i).GetURI()));

	return Edit(client, "save", name,
		    mode == PlaylistSaveMode::CREATE
		    ? TidalPlaylistSession::Mode::NEW
		    : TidalPlaylistSession::Mode::EXISTING,
		    [&ids, mode](auto &session){
		if (mode == PlaylistSaveMode::REPLACE)
			session.Clear();
		session.Append(ids);
	});
}

CommandResult
TidalPlaylistRename(Client &, const char *from, const char *to)
{
	RenameTidalPlaylist(*GetTidalCatalog(), from, to,
			    OnTidalPlaylistModified);
	return CommandResult::OK;
}

CommandResult
TidalPlaylistRemove(Client &, const char *name)
{
	DeleteTidalPlaylist(*GetTidalCatalog(), name, OnTidalPlaylistModified);
	return CommandResult::OK;
}

CommandResult
handle_tidalfavorite(Client &, Request args, Response &r)
{
	auto *const catalog = GetTidalCatalog();
	if (catalog == nullptr) {
		r.Error(ACK_ERROR_NO_EXIST, "No Tidal database");
		return CommandResult::ERROR;
	}

	const std::string_view action = args[0];

	const auto type = ParseTidalFavoriteType(args[1]);
	if (!type) {
		r.FmtError(ACK_ERROR_ARG, "Unknown type: {}", args[1]);
		return CommandResult::ERROR;
	}

	if (action == "list"sv) {
		if (args.size() != 2) {
			r.Error(ACK_ERROR_ARG, "Too many arguments");
			return CommandResult::ERROR;
		}

		for (const auto &id : ListTidalFavorites(*catalog, *type)) {
			switch (*type) {
			case TidalFavoriteType::ALBUM:
				r.Fmt("TIDAL_ALBUMID: {}\n", id);
				break;

			case TidalFavoriteType::ARTIST:
				r.Fmt("TIDAL_ARTISTID: {}\n", id);
				break;

			case TidalFavoriteType::MIX:
				r.Fmt("TIDAL_MIXID: {}\n", id);
				break;

			case TidalFavoriteType::TRACK:
				r.Fmt("file: tidal://track/{}\n", id);
				break;
			}
		}

		return CommandResult::OK;
	}

	const bool add = action == "add"sv;
	if (!add && action != "delete"sv) {
		r.FmtError(ACK_ERROR_ARG, "Unknown action: {}", args[0]);
		return CommandResult::ERROR;
	}

	if (args.size() != 3 ||
	    !(*type == TidalFavoriteType::MIX
	      ? IsTidalMixId(args[2])
	      : IsTidalId(args[2]))) {
		r.Error(ACK_ERROR_ARG, "Tidal id expected");
		return CommandResult::ERROR;
	}

	/* this throws OperationPending */
	SetTidalFavorite(*catalog, *type, args[2], add,
			 *type == TidalFavoriteType::TRACK
			 ? OnTidalPlaylistModified
			 : OnTidalDatabaseModified);
}

CommandResult
handle_tidalid(Client &, Request args, Response &r)
{
	const auto item = ResolveTidalDirectory(args[0]);

	switch (item.type) {
	case TidalItemId::Type::ALBUM:
		r.Fmt("TIDAL_ALBUMID: {}\n", item.id);
		break;

	case TidalItemId::Type::ARTIST:
		r.Fmt("TIDAL_ARTISTID: {}\n", item.id);
		break;

	case TidalItemId::Type::MIX:
		r.Fmt("TIDAL_MIXID: {}\n", item.id);
		break;

	case TidalItemId::Type::PLAYLIST:
		r.Fmt("TIDAL_PLAYLISTID: {}\n", item.id);
		break;
	}

	return CommandResult::OK;
}

[[gnu::pure]]
static std::optional<TidalInfoType>
ParseInfoType(std::string_view s) noexcept
{
	if (s == "album"sv)
		return TidalInfoType::ALBUM;
	else if (s == "artist"sv)
		return TidalInfoType::ARTIST;
	else if (s == "track"sv)
		return TidalInfoType::TRACK;
	else if (s == "lyrics"sv)
		return TidalInfoType::LYRICS;
	else
		return std::nullopt;
}

CommandResult
handle_tidalinfo(Client &, Request args, Response &r)
{
	auto *catalog = GetTidalCatalog();
	if (catalog == nullptr) {
		r.Error(ACK_ERROR_NO_EXIST, "No Tidal database");
		return CommandResult::ERROR;
	}

	const auto type = ParseInfoType(args[0]);
	if (!type) {
		r.FmtError(ACK_ERROR_ARG, "Unknown type: {}", args[0]);
		return CommandResult::ERROR;
	}

	std::string_view id{args[1]};
	if (*type == TidalInfoType::TRACK || *type == TidalInfoType::LYRICS)
		/* the URI of a track is accepted as well, because
		   that is what clients have */
		if (const auto track_id = ParseTidalTrackUri(id);
		    !track_id.empty())
			id = track_id;

	if (!IsTidalId(id)) {
		r.Error(ACK_ERROR_ARG, "Tidal id expected");
		return CommandResult::ERROR;
	}

	/* this throws OperationPending */
	for (const auto &[name, value] : catalog->GetInfo(*type, id))
		r.Fmt("{}: {}\n", name, value);

	return CommandResult::OK;
}
