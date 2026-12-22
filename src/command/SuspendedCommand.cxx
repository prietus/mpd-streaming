// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#include "SuspendedCommand.hxx"
#include "CommandError.hxx"
#include "Request.hxx"
#include "client/Client.hxx"
#include "client/Response.hxx"

#include <algorithm>
#include <array>
#include <cassert>
#include <string_view>

using std::string_view_literals::operator""sv;

/**
 * After a command was suspended this many times, it is executed
 * without allowing further interruptions (i.e. it may block).  This
 * prevents it from being repeated forever, e.g. if its data doesn't
 * fit in the cache.
 */
static constexpr unsigned MAX_SUSPENDED = 16;

/* this list must be sorted */
static constexpr std::array suspendable_commands{
	"add"sv,
	"addid"sv,
	"albumart"sv,
	"count"sv,
	"find"sv,
	"findadd"sv,
	"list"sv,
	"listall"sv,
	"listallinfo"sv,
	"listfiles"sv,
	"listplaylist"sv,
	"listplaylistinfo"sv,
	"listplaylists"sv,
	"load"sv,
	"lsinfo"sv,
	"playlistadd"sv,
	"playlistclear"sv,
	"playlistdelete"sv,
	"playlistlength"sv,
	"playlistmove"sv,
	"qobuzfavorite"sv,
	"qobuzid"sv,
	"qobuzinfo"sv,
	"readpicture"sv,
	"rename"sv,
	"rm"sv,
	"save"sv,
	"search"sv,
	"searchadd"sv,
	"searchaddpl"sv,
	"searchcount"sv,
	"searchplaylist"sv,
	"tidalfavorite"sv,
	"tidalid"sv,
	"tidalinfo"sv,
};

/**
 * Those #suspendable_commands which modify the queue.
 */
static constexpr std::array queue_commands{
	"add"sv,
	"addid"sv,
	"findadd"sv,
	"load"sv,
	"searchadd"sv,
};

static_assert(std::is_sorted(suspendable_commands.begin(),
			     suspendable_commands.end()));

bool
IsSuspendableCommand(const char *_name, bool in_command_list) noexcept
{
	const std::string_view name{_name};

	return std::binary_search(suspendable_commands.begin(),
				  suspendable_commands.end(), name) &&
		!(in_command_list &&
		  std::find(queue_commands.begin(), queue_commands.end(),
			    name) != queue_commands.end());
}

SuspendedCommand::SuspendedCommand(Client &_client,
				   const char *_name, CommandHandler _handler,
				   Request _args, unsigned _list_index,
				   unsigned _n_suspended,
				   std::shared_ptr<PendingOperation> &&_operation) noexcept
	:client(_client), name(_name), handler(_handler),
	 args(_args.begin(), _args.end()),
	 list_index(_list_index),
	 n_suspended(_n_suspended),
	 operation(std::move(_operation))
{
	assert(operation);
}

CommandResult
SuspendedCommand::Invoke(Client &client, const char *name,
			 CommandHandler handler,
			 Request args, Response &response,
			 unsigned list_index,
			 unsigned n_suspended)
{
	std::shared_ptr<PendingOperation> operation;

	try {
		const ScopeAllowPending allow_pending{n_suspended < MAX_SUSPENDED};
		return handler(client, args, response);
	} catch (OperationPending &e) {
		operation = std::move(e.operation);
	}

	std::unique_ptr<SuspendedCommand> sc{
		new SuspendedCommand(client, name, handler, args,
				     list_index, n_suspended + 1, std::move(operation)),
	};

	auto &sc_ref = *sc;
	client.SetBackgroundCommand(std::move(sc));
	sc_ref.operation->Start(BIND_METHOD(sc_ref, &SuspendedCommand::OnOperationFinished));
	return CommandResult::BACKGROUND;
}

void
SuspendedCommand::OnOperationFinished() noexcept
{
	/* take ownership of this object; it will be deleted when this
	   method returns */
	const auto self = client.TakeFinishedBackgroundCommand();

	Response response{client, list_index};
	response.SetCommand(name);

	std::vector<const char *> argv;
	argv.reserve(args.size());
	for (const auto &i : args)
		argv.push_back(i.c_str());

	CommandResult result;

	try {
		result = operation->Finish()
			? CommandResult::OK
			: Invoke(client, name, handler, Request{argv}, response,
				 list_index, n_suspended);
	} catch (...) {
		PrintError(response, std::current_exception());
		result = CommandResult::ERROR;
	}

	if (result == CommandResult::BACKGROUND)
		/* suspended again */
		return;

	assert(result == CommandResult::OK || result == CommandResult::ERROR);

	/* this may destroy the client */
	client.OnBackgroundCommandFinished(result);
}
