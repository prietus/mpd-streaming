// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#include "PlaylistWrite.hxx"
#include "Cache.hxx"
#include "Catalog.hxx"
#include "input/plugins/QobuzJson.hxx"

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cassert>
#include <chrono>
#include <iterator>
#include <stdexcept>

using std::string_view_literals::operator""sv;

/**
 * How often and how long to wait for the list of playlists to show a
 * modification; it has been seen to take half a second.
 */
static constexpr unsigned MAX_SETTLE = 16;
static constexpr std::chrono::milliseconds SETTLE_INTERVAL{250};

static std::string
MakeMoveRequest(std::string_view playlist_id,
		std::span<const std::string> entry_ids,
		std::size_t position) noexcept
{
	/* positions are counted from 1 here */
	return fmt::format("playlist/updateTracksPosition?playlist_id={}&playlist_track_ids={}&insert_before={}"sv,
			   playlist_id, fmt::join(entry_ids, ","sv),
			   position + 1);
}

std::string
QobuzPlaylistEntries::Remove(std::string_view playlist_id,
			     std::span<const std::size_t> indices) noexcept
{
	std::vector<std::string> removed;
	removed.reserve(indices.size());
	for (const auto i : indices) {
		assert(i < ids.size());
		removed.push_back(ids[i]);
	}

	/* the last one first, so the other indices remain valid */
	std::vector<std::size_t> sorted{indices.begin(), indices.end()};
	std::sort(sorted.begin(), sorted.end(), std::greater<>{});
	for (const auto i : sorted)
		ids.erase(std::next(ids.begin(), i));

	return fmt::format("playlist/deleteTracks?playlist_id={}&playlist_track_ids={}"sv,
			   playlist_id, fmt::join(removed, ","sv));
}

std::string
QobuzPlaylistEntries::Move(std::string_view playlist_id,
			   std::span<const std::size_t> indices,
			   std::size_t position) noexcept
{
	assert(!indices.empty());

	const std::size_t first = indices.front(), n = indices.size();
	assert(position < first);
	assert(first + n <= ids.size());

	const auto begin = std::next(ids.begin(), first);
	const std::vector<std::string> moved{begin, std::next(begin, n)};

	std::rotate(std::next(ids.begin(), position), begin, std::next(begin, n));

	return MakeMoveRequest(playlist_id, moved, position);
}

void
QobuzPlaylistEntries::Append(std::span<const std::string> new_ids) noexcept
{
	ids.insert(ids.end(), new_ids.begin(), new_ids.end());
}

std::string
QobuzPlaylistEntries::MoveLast(std::string_view playlist_id, std::size_t n,
			       std::size_t position) noexcept
{
	assert(n > 0);
	assert(position + n < ids.size());

	const auto begin = std::prev(ids.end(), n);
	const std::vector<std::string> moved{begin, ids.end()};

	std::rotate(std::next(ids.begin(), position), begin, ids.end());

	return MakeMoveRequest(playlist_id, moved, position);
}

QobuzPlaylistWrite::QobuzPlaylistWrite(EventLoop &_event_loop, QobuzClient &_client,
				       std::shared_ptr<QobuzResponseCache> _cache,
				       QobuzPlaylistModified &&_modified,
				       std::string_view _id,
				       std::vector<std::string> &&entry_ids,
				       std::vector<QobuzWriteStep> &&_steps) noexcept
	:event_loop(_event_loop), client(_client), cache(std::move(_cache)),
	 modified(std::move(_modified)),
	 id(_id), entries(std::move(entry_ids)), steps(std::move(_steps)),
	 settle_timer(_event_loop, BIND_THIS_METHOD(Settle))
{
	assert(!steps.empty());
}

QobuzPlaylistWrite::~QobuzPlaylistWrite() noexcept
{
	if (running) {
		/* canceled: we don't know whether the last request was
		   handled by the server */
		settle_timer.Cancel();
		fetch.reset();
		Invalidate();
	}
}

void
QobuzPlaylistWrite::Start(Callback _callback) noexcept
{
	callback = _callback;
	running = true;
	Next();
}

bool
QobuzPlaylistWrite::Finish()
{
	assert(!running);

	if (error)
		std::rethrow_exception(error);

	return true;
}

void
QobuzPlaylistWrite::Next() noexcept
{
	assert(next_step < steps.size());

	const auto &step = steps[next_step];
	std::string path;

	switch (step.type) {
	case QobuzWriteStep::Type::SIMPLE:
	case QobuzWriteStep::Type::CREATE:
	case QobuzWriteStep::Type::RENAME:
	case QobuzWriteStep::Type::DELETE:
		path = step.path;
		break;

	case QobuzWriteStep::Type::REMOVE:
		path = entries.Remove(id, step.indices);
		break;

	case QobuzWriteStep::Type::MOVE:
		path = entries.Move(id, step.indices, step.position);
		break;

	case QobuzWriteStep::Type::INSERT:
		switch (stage) {
		case Stage::ADD:
			/* "no_duplicate" would skip tracks which are
			   already in the playlist */
			path = fmt::format("playlist/addTracks?playlist_id={}&track_ids={}&no_duplicate=false"sv,
					   id, fmt::join(step.track_ids, ","sv));
			break;

		case Stage::LOAD:
			path = load_path;
			break;

		case Stage::MOVE:
			path = entries.MoveLast(id, step.track_ids.size(),
						step.position);
			break;
		}

		break;
	}

	std::vector<std::string> paths;
	paths.emplace_back(std::move(path));
	fetch.emplace(event_loop, client, std::move(paths),
		      BIND_THIS_METHOD(OnResponse));
	fetch->Start(QOBUZ_FETCH_TIMEOUT);
}

void
QobuzPlaylistWrite::Invalidate() noexcept
{
	cache->Forget("playlist/getUserPlaylists"sv);
	cache->Forget("favorite/getUserFavorites"sv);

	if (!id.empty())
		cache->Forget(fmt::format("playlist/get?playlist_id={}&"sv, id));

	if (modified)
		modified();
}

void
QobuzPlaylistWrite::Done() noexcept
{
	running = false;
	Invalidate();

	if (settled)
		cache->Put(MakeQobuzPlaylistsRequest(), std::move(*settled),
			   std::chrono::steady_clock::now());

	/* this may destroy this object */
	callback();
}

bool
QobuzPlaylistWrite::HandleResponse(std::string_view body)
{
	const auto &step = steps[next_step];

	switch (step.type) {
	case QobuzWriteStep::Type::SIMPLE:
	case QobuzWriteStep::Type::REMOVE:
	case QobuzWriteStep::Type::MOVE:
		return true;

	case QobuzWriteStep::Type::CREATE:
		id = QobuzJson::GetId(nlohmann::json::parse(body));
		if (!IsQobuzId(id))
			throw std::runtime_error{"Malformed response from Qobuz"};

		expect = Expect::PRESENT;
		return true;

	case QobuzWriteStep::Type::RENAME:
		expect = Expect::PRESENT;
		expect_name = step.name;
		return true;

	case QobuzWriteStep::Type::DELETE:
		expect = Expect::ABSENT;
		return true;

	case QobuzWriteStep::Type::INSERT:
		break;
	}

	const std::size_t n = step.track_ids.size();
	const bool at_end = step.position == entries.size();

	switch (stage) {
	case Stage::ADD:
		if (at_end && next_step + 1 == steps.size())
			/* nobody needs to know the ids of the new
			   entries */
			return true;

		{
			/* Qobuz skips tracks which do not exist, and
			   the playlist may have been modified by
			   somebody else meanwhile, so ask for the
			   last entries and check them */
			const auto j = nlohmann::json::parse(body);
			const std::size_t total = QobuzJson::GetUnsigned(j, "tracks_count"sv);
			if (total < n)
				throw std::runtime_error{"Qobuz has not added all songs to the playlist"};

			load_path = fmt::format("playlist/get?playlist_id={}&extra=tracks&limit={}&offset={}"sv,
						id, n, total - n);
		}

		stage = Stage::LOAD;
		return false;

	case Stage::LOAD:
		{
			const auto added = ParseQobuzPlaylistEntries(nlohmann::json::parse(body));

			std::vector<std::string> new_ids;
			new_ids.reserve(n);
			for (std::size_t i = 0; i < added.size() && i < n; ++i)
				if (added[i].track_id == step.track_ids[i])
					new_ids.push_back(added[i].id);

			if (added.size() != n || new_ids.size() != n)
				throw std::runtime_error{"Qobuz has not added all songs to the playlist; some of the changes may be missing"};

			entries.Append(new_ids);
		}

		if (at_end)
			return true;

		stage = Stage::MOVE;
		return false;

	case Stage::MOVE:
		return true;
	}

	return true;
}

void
QobuzPlaylistWrite::OnResponse() noexcept
{
	auto &result = fetch->GetResults().front();

	bool finished = false;

	if (result.error)
		error = std::move(result.error);
	else {
		try {
			finished = HandleResponse(result.body);
		} catch (const nlohmann::json::exception &) {
			error = std::make_exception_ptr(std::runtime_error{"Malformed response from Qobuz"});
		} catch (...) {
			error = std::current_exception();
		}
	}

	if (finished) {
		stage = Stage::ADD;
		++next_step;
	}

	if (!error && next_step < steps.size()) {
		Next();
		return;
	}

	/* even if a later step has failed, the list of playlists may
	   have changed */
	if (expect != Expect::NOTHING)
		Settle();
	else
		Done();
}

void
QobuzPlaylistWrite::Settle() noexcept
{
	++n_settle;

	std::vector<std::string> paths;
	paths.emplace_back(MakeQobuzPlaylistsRequest());
	fetch.emplace(event_loop, client, std::move(paths),
		      BIND_THIS_METHOD(OnSettleResponse));
	fetch->Start(QOBUZ_FETCH_TIMEOUT);
}

bool
QobuzPlaylistWrite::IsSettled(std::string_view body) const noexcept
try {
	const auto playlists = ParseQobuzPlaylists(nlohmann::json::parse(body));
	const auto i = std::find_if(playlists.begin(), playlists.end(),
				    [this](const auto &p){ return p.id == id; });

	if (expect == Expect::ABSENT)
		return i == playlists.end();

	return i != playlists.end() &&
		(expect_name.empty() || i->title == expect_name);
} catch (...) {
	return false;
}

void
QobuzPlaylistWrite::OnSettleResponse() noexcept
{
	auto &result = fetch->GetResults().front();

	if (result.error) {
		/* the modification itself was done; whoever reads the
		   list next will see this error, if it persists */
		Done();
		return;
	}

	if (IsSettled(result.body))
		settled.emplace(std::move(result));
	else if (n_settle < MAX_SETTLE) {
		settle_timer.Schedule(SETTLE_INTERVAL);
		return;
	}

	Done();
}
