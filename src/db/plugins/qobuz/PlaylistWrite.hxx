// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#pragma once

#include "Fetch.hxx"
#include "Playlists.hxx"
#include "event/FineTimerEvent.hxx"
#include "event/PendingOperation.hxx"

#include <cstddef>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

class EventLoop;
class QobuzClient;
class QobuzResponseCache;

/**
 * The entries of a Qobuz playlist while it is being modified.  Qobuz
 * refers to an entry by its id ("playlist_track_id") and not by its
 * position; this class knows which entry is where, and makes the
 * requests which remove and move entries.
 *
 * All indices must be valid.
 */
class QobuzPlaylistEntries {
	std::vector<std::string> ids;

public:
	QobuzPlaylistEntries() noexcept = default;

	explicit QobuzPlaylistEntries(std::vector<std::string> &&_ids) noexcept
		:ids(std::move(_ids)) {}

	std::size_t size() const noexcept {
		return ids.size();
	}

	const std::vector<std::string> &GetIds() const noexcept {
		return ids;
	}

	/**
	 * Remove the entries at the given indices.
	 *
	 * @return the request
	 */
	std::string Remove(std::string_view playlist_id,
			   std::span<const std::size_t> indices) noexcept;

	/**
	 * Move a block of consecutive entries towards the beginning.
	 *
	 * @param indices the indices of the block
	 * @param position its new index, which is less than its old one
	 * @return the request
	 */
	std::string Move(std::string_view playlist_id,
			 std::span<const std::size_t> indices,
			 std::size_t position) noexcept;

	/**
	 * Entries were added at the end of the playlist.
	 */
	void Append(std::span<const std::string> new_ids) noexcept;

	/**
	 * Move the last entries towards the beginning.
	 *
	 * @param n the number of entries to move
	 * @return the request
	 */
	std::string MoveLast(std::string_view playlist_id, std::size_t n,
			     std::size_t position) noexcept;
};

/**
 * One modification of a Qobuz playlist or of the user's favorites.
 * The indices and positions of each step refer to the playlist as the
 * previous steps have left it.
 */
struct QobuzWriteStep {
	enum class Type {
		/** send #path */
		SIMPLE,

		/**
		 * Send #path, which creates a playlist; the following
		 * steps modify that one.
		 */
		CREATE,

		/** send #path, which gives the playlist the name #name */
		RENAME,

		/** send #path, which deletes the playlist */
		DELETE,

		/** remove the entries at #indices */
		REMOVE,

		/**
		 * move the (consecutive) entries at #indices to
		 * #position, which is less than the first index
		 */
		MOVE,

		/** insert #track_ids at #position */
		INSERT,
	} type;

	std::string path;

	std::vector<std::size_t> indices;
	std::vector<std::string> track_ids;
	std::size_t position = 0;

	std::string name{};
};

/**
 * Sends a sequence of modifications to Qobuz, one after another, and
 * stops after the first error.
 *
 * For a moment after a playlist was created, renamed or deleted,
 * Qobuz still answers with the old list of playlists.  Therefore
 * this operation does not finish before that list shows the
 * modification (or until it gives up waiting): clients read the list
 * as soon as they are told that it has changed.
 */
class QobuzPlaylistWrite final : public PendingOperation {
	EventLoop &event_loop;
	QobuzClient &client;

	const std::shared_ptr<QobuzResponseCache> cache;

	const QobuzPlaylistModified modified;

	/**
	 * The id of the playlist; empty if there is none (yet).
	 */
	std::string id;

	QobuzPlaylistEntries entries;

	const std::vector<QobuzWriteStep> steps;

	std::size_t next_step = 0;

	/**
	 * Qobuz adds tracks only at the end of a playlist.  To insert
	 * them elsewhere, they are added (#ADD), then the ids of the
	 * new entries are loaded (#LOAD), and then these are moved
	 * (#MOVE).  The other kinds of steps are done with one
	 * request.
	 */
	enum class Stage {
		ADD,
		LOAD,
		MOVE,
	} stage = Stage::ADD;

	/**
	 * The request of #Stage::LOAD.
	 */
	std::string load_path;

	/**
	 * What the list of playlists shall show after all steps are
	 * done.
	 */
	enum class Expect {
		NOTHING,

		/**
		 * the playlist, with #expect_name unless that is
		 * empty
		 */
		PRESENT,

		ABSENT,
	} expect = Expect::NOTHING;

	std::string expect_name;

	/**
	 * How often was the list of playlists loaded?
	 */
	unsigned n_settle = 0;

	FineTimerEvent settle_timer;

	/**
	 * The list of playlists which shows the modification; it
	 * goes into the cache.
	 */
	std::optional<QobuzFetchResult> settled;

	std::optional<QobuzAsyncFetch> fetch;

	Callback callback;

	std::exception_ptr error;

	bool running = false;

public:
	/**
	 * @param _id the id of the playlist; empty if it will be
	 * created by the first step or if the steps do not refer to
	 * a playlist
	 * @param entry_ids the ids of all entries of the playlist
	 */
	QobuzPlaylistWrite(EventLoop &_event_loop, QobuzClient &_client,
			   std::shared_ptr<QobuzResponseCache> _cache,
			   QobuzPlaylistModified &&_modified,
			   std::string_view _id,
			   std::vector<std::string> &&entry_ids,
			   std::vector<QobuzWriteStep> &&_steps) noexcept;

	~QobuzPlaylistWrite() noexcept override;

	/* virtual methods from PendingOperation */
	void Start(Callback _callback) noexcept override;
	bool Finish() override;

private:
	void Next() noexcept;
	void Done() noexcept;

	/**
	 * Discard all cached data which may be obsolete now.
	 */
	void Invalidate() noexcept;

	/**
	 * Handle the response to the request of the current step.
	 * Throws on error.
	 *
	 * @return true if the step is finished
	 */
	bool HandleResponse(std::string_view body);

	void OnResponse() noexcept;

	/**
	 * Load the list of playlists, see #expect.
	 */
	void Settle() noexcept;

	/**
	 * Does this list of playlists show the modification?
	 */
	bool IsSettled(std::string_view body) const noexcept;

	void OnSettleResponse() noexcept;
};
