// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#pragma once

#include "CommandResult.hxx"

class Client;
class Request;
class Response;

/**
 * "qobuzinfo": tell what Qobuz knows about an album, an artist or a
 * track.
 */
CommandResult
handle_qobuzinfo(Client &client, Request args, Response &r);
