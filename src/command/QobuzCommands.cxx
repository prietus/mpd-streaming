// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#include "QobuzCommands.hxx"
#include "Request.hxx"
#include "client/Response.hxx"
#include "db/plugins/qobuz/Catalog.hxx"
#include "db/plugins/qobuz/Glue.hxx"
#include "protocol/Ack.hxx"

#include <optional>
#include <string_view>

using std::string_view_literals::operator""sv;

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
