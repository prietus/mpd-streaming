// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#include "QobuzCommands.hxx"
#include "Request.hxx"
#include "PlaylistSave.hxx"
#include "PlaylistError.hxx"
#include "Idle.hxx"
#include "client/Client.hxx"
#include "client/PendingEdit.hxx"
#include "client/Response.hxx"
#include "db/Interface.hxx"
#include "db/Selection.hxx"
#include "db/plugins/qobuz/Catalog.hxx"
#include "db/plugins/qobuz/Glue.hxx"
#include "db/plugins/qobuz/Playlists.hxx"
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
OnQobuzPlaylistModified()
{
	idle_add(IDLE_STORED_PLAYLIST);
}

/**
 * The favorite albums and artists are directories of the database.
 */
static void
OnQobuzDatabaseModified()
{
	idle_add(IDLE_DATABASE);
}

/**
 * Commands which can be combined by #QobuzPlaylistPendingEdit.  The
 * first argument of all of them is the playlist name.
 */
static constexpr std::array edit_commands{
	"playlistadd"sv,
	"playlistclear"sv,
	"playlistdelete"sv,
	"playlistmove"sv,
};

namespace {

class QobuzPlaylistPendingEdit final : public PendingEdit {
	const std::unique_ptr<QobuzPlaylistSession> session;

	const char *command;

public:
	QobuzPlaylistPendingEdit(std::unique_ptr<QobuzPlaylistSession> &&_session,
				 const char *_command) noexcept
		:session(std::move(_session)), command(_command) {}

	QobuzPlaylistSession &GetSession() noexcept {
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
		session->Commit(OnQobuzPlaylistModified);
	}
};

} // anonymous namespace

bool
QobuzPlaylistPendingEdit::IsContinuedBy(const std::string &line) const noexcept
try {
	/* the Tokenizer modifies the string */
	std::string copy{line};
	Tokenizer tokenizer{copy.data()};

	const char *word = tokenizer.NextWord();
	if (word == nullptr ||
	    std::find(edit_commands.begin(), edit_commands.end(),
		      std::string_view{word}) == edit_commands.end())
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
 * @param f a function which modifies the #QobuzPlaylistSession; must
 * not throw #OperationPending
 */
template<typename F>
static CommandResult
Edit(Client &client, const char *command,
     std::string_view name, QobuzPlaylistSession::Mode mode,
     F &&f)
{
	/* a pending edit of anything else was committed before this
	   command, see PendingEdit::IsContinuedBy() */
	auto *pending = static_cast<QobuzPlaylistPendingEdit *>(client.GetPendingEdit());
	if (pending != nullptr) {
		assert(pending->GetSession().GetName() == name);

		f(pending->GetSession());
		pending->SetCommandName(command);
		return CommandResult::OK;
	}

	auto session = QobuzPlaylistSession::Open(*GetQobuzCatalog(), name, mode);

	const ScopeAllowPending no_pending{false};
	f(*session);

	auto edit = std::make_unique<QobuzPlaylistPendingEdit>(std::move(session),
							       command);
	client.SetPendingEdit(std::move(edit));
	return CommandResult::OK;
}

static std::string
CheckTrackId(std::string_view uri)
{
	const auto id = ParseQobuzTrackUri(uri);
	if (id.empty())
		throw PlaylistError{PlaylistResult::NO_SUCH_SONG,
			"Only songs from Qobuz can be added to a Qobuz playlist"};

	return std::string{id};
}

static CommandResult
Add(Client &client, std::string_view name,
    const std::vector<std::string> &ids, unsigned position)
{
	if (ids.empty())
		return CommandResult::OK;

	return Edit(client, "playlistadd", name, QobuzPlaylistSession::Mode::ANY,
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
QobuzPlaylistAdd(Client &client, const char *name,
		 const DatabaseSelection &selection, unsigned position)
{
	std::vector<std::string> ids;
	client.GetDatabaseOrThrow().Visit(selection, [&ids](const LightSong &song){
		ids.emplace_back(CheckTrackId(song.uri));
	});

	return Add(client, name, ids, position);
}

CommandResult
QobuzPlaylistAdd(Client &client, const char *name, const char *uri,
		 unsigned position)
{
	if (UriHasScheme(uri))
		return Add(client, name, {CheckTrackId(uri)}, position);

	return QobuzPlaylistAdd(client, name,
				DatabaseSelection{uri, true, nullptr},
				position);
}

CommandResult
QobuzPlaylistDelete(Client &client, const char *name, RangeArg range)
{
	return Edit(client, "playlistdelete", name, QobuzPlaylistSession::Mode::EXISTING,
		    [range](auto &session) mutable {
		if (!range.CheckAdjustEnd(session.size()))
			throw PlaylistError::BadRange();

		session.Remove(range.start, range.end);
	});
}

CommandResult
QobuzPlaylistMove(Client &client, const char *name, RangeArg from, unsigned to)
{
	return Edit(client, "playlistmove", name, QobuzPlaylistSession::Mode::EXISTING,
		    [from, to](auto &session){
		if (from.end > session.size() ||
		    to > session.size() - from.Count())
			throw PlaylistError::BadRange();

		session.Move(from.start, from.end, to);
	});
}

CommandResult
QobuzPlaylistClear(Client &client, const char *name)
{
	return Edit(client, "playlistclear", name, QobuzPlaylistSession::Mode::EXISTING,
		    [](auto &session){ session.Clear(); });
}

CommandResult
QobuzPlaylistSave(Client &client, const char *name, PlaylistSaveMode mode)
{
	const auto &queue = client.GetPlaylist().queue;

	std::vector<std::string> ids;
	ids.reserve(queue.GetLength());
	for (unsigned i = 0; i < queue.GetLength(); ++i)
		ids.emplace_back(CheckTrackId(queue.Get(i).GetURI()));

	return Edit(client, "save", name,
		    mode == PlaylistSaveMode::CREATE
		    ? QobuzPlaylistSession::Mode::NEW
		    : QobuzPlaylistSession::Mode::EXISTING,
		    [&ids, mode](auto &session){
		if (mode == PlaylistSaveMode::REPLACE)
			session.Clear();
		session.Append(ids);
	});
}

CommandResult
QobuzPlaylistRename(Client &, const char *from, const char *to)
{
	RenameQobuzPlaylist(*GetQobuzCatalog(), from, to,
			    OnQobuzPlaylistModified);
	return CommandResult::OK;
}

CommandResult
QobuzPlaylistRemove(Client &, const char *name)
{
	DeleteQobuzPlaylist(*GetQobuzCatalog(), name, OnQobuzPlaylistModified);
	return CommandResult::OK;
}

CommandResult
handle_qobuzid(Client &, Request args, Response &r)
{
	const auto item = ResolveQobuzDirectory(args[0]);

	switch (item.type) {
	case QobuzItemId::Type::ALBUM:
		r.Fmt("QOBUZ_ALBUMID: {}\n", item.id);
		break;

	case QobuzItemId::Type::ARTIST:
		r.Fmt("QOBUZ_ARTISTID: {}\n", item.id);
		break;

	case QobuzItemId::Type::PLAYLIST:
		r.Fmt("QOBUZ_PLAYLISTID: {}\n", item.id);
		break;
	}

	return CommandResult::OK;
}

CommandResult
handle_qobuzfavorite(Client &, Request args, Response &r)
{
	auto *const catalog = GetQobuzCatalog();
	if (catalog == nullptr) {
		r.Error(ACK_ERROR_NO_EXIST, "No Qobuz database");
		return CommandResult::ERROR;
	}

	const std::string_view action = args[0];

	const auto type = ParseQobuzFavoriteType(args[1]);
	if (!type) {
		r.FmtError(ACK_ERROR_ARG, "Unknown type: {}", args[1]);
		return CommandResult::ERROR;
	}

	if (action == "list"sv) {
		if (args.size() != 2) {
			r.Error(ACK_ERROR_ARG, "Too many arguments");
			return CommandResult::ERROR;
		}

		for (const auto &id : ListQobuzFavorites(*catalog, *type)) {
			switch (*type) {
			case QobuzFavoriteType::ALBUM:
				r.Fmt("QOBUZ_ALBUMID: {}\n", id);
				break;

			case QobuzFavoriteType::ARTIST:
				r.Fmt("QOBUZ_ARTISTID: {}\n", id);
				break;

			case QobuzFavoriteType::TRACK:
				r.Fmt("file: qobuz://track/{}\n", id);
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

	if (args.size() != 3) {
		r.Error(ACK_ERROR_ARG, "Qobuz id expected");
		return CommandResult::ERROR;
	}

	std::string_view id{args[2]};
	if (*type == QobuzFavoriteType::TRACK)
		/* the URI of a track is accepted as well, because
		   that is what clients have */
		if (const auto track_id = ParseQobuzTrackUri(id);
		    !track_id.empty())
			id = track_id;

	if (!IsQobuzId(id)) {
		r.Error(ACK_ERROR_ARG, "Qobuz id expected");
		return CommandResult::ERROR;
	}

	/* this throws OperationPending */
	SetQobuzFavorite(*catalog, *type, id, add,
			 *type == QobuzFavoriteType::TRACK
			 ? OnQobuzPlaylistModified
			 : OnQobuzDatabaseModified);
}

[[gnu::pure]]
static std::optional<QobuzInfoType>
ParseInfoType(std::string_view s) noexcept
{
	if (s == "album"sv)
		return QobuzInfoType::ALBUM;
	else if (s == "artist"sv)
		return QobuzInfoType::ARTIST;
	else if (s == "track"sv)
		return QobuzInfoType::TRACK;
	else
		return std::nullopt;
}

CommandResult
handle_qobuzinfo(Client &, Request args, Response &r)
{
	const auto type = ParseInfoType(args[0]);
	if (!type) {
		r.FmtError(ACK_ERROR_ARG, "Unknown type: {}", args[0]);
		return CommandResult::ERROR;
	}

	std::string_view id{args[1]};
	if (*type == QobuzInfoType::TRACK)
		/* the URI of a track is accepted as well, because
		   that is what clients have */
		if (const auto track_id = ParseQobuzTrackUri(id);
		    !track_id.empty())
			id = track_id;

	if (!IsQobuzId(id)) {
		r.Error(ACK_ERROR_ARG, "Qobuz id expected");
		return CommandResult::ERROR;
	}

	/* this throws OperationPending */
	for (const auto &[name, value] : ReadQobuzInfo(*type, id))
		r.Fmt("{}: {}\n", name, value);

	return CommandResult::OK;
}
