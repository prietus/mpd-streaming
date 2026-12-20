// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#pragma once

#include "fs/AllocatedPath.hxx"
#include "pcm/AudioFormat.hxx"
#include "protocol/RangeArg.hxx"
#include "song/DetachedSong.hxx"

#include <chrono>
#include <functional>
#include <memory>
#include <optional>

/**
 * A song which has been played.
 */
struct PlayHistoryEntry {
	/**
	 * When did the song start?
	 */
	std::chrono::system_clock::time_point start;

	/**
	 * For how long has it played?  Pauses do not count, and
	 * neither does what was skipped by seeking.
	 */
	std::chrono::milliseconds played;

	/**
	 * The song, with the audio format in which it was decoded.
	 */
	DetachedSong song;
};

/**
 * Follows what one player does, and tells when a song has ended and
 * for how long it has played.
 */
class PlayTracker {
	struct Current {
		std::unique_ptr<DetachedSong> song;
		unsigned id;
		std::chrono::system_clock::time_point start;
		AudioFormat audio_format = AudioFormat::Undefined();
		std::chrono::steady_clock::duration played{};

		/**
		 * Since when has the song been playing without a
		 * pause?  Not set while the player is paused.
		 */
		std::optional<std::chrono::steady_clock::time_point> since;
	};

	std::optional<Current> current;

public:
	/**
	 * The shortest play which is worth an entry.
	 */
	static constexpr std::chrono::seconds MIN_PLAYED{1};

	/**
	 * Call this whenever the player may have changed.
	 *
	 * @param song the current song; nullptr if the player has
	 * stopped
	 * @param id the id of the song in the queue
	 * @param started true if a song has started since the last
	 * call (which may be the same song again)
	 * @param playing false if the player is paused
	 * @param audio_format the format in which the song is
	 * decoded; may be undefined as long as the decoder has not
	 * started
	 * @return the play which has ended, if there is one
	 */
	std::optional<PlayHistoryEntry> Update(const DetachedSong *song,
					       unsigned id, bool started,
					       bool playing,
					       const AudioFormat &audio_format,
					       std::chrono::steady_clock::time_point steady_now,
					       std::chrono::system_clock::time_point system_now) noexcept;

private:
	std::optional<PlayHistoryEntry> Finish(std::chrono::steady_clock::time_point steady_now) noexcept;
};

/**
 * A file with all songs which have been played, the oldest first.
 * Plays are only ever appended to it.
 */
class PlayHistory {
	const AllocatedPath path;

public:
	explicit PlayHistory(AllocatedPath &&_path) noexcept
		:path(std::move(_path)) {}

	/**
	 * Throws on error.
	 */
	void Append(const PlayHistoryEntry &entry) const;

	/**
	 * Invoke the function for each play in the given range.  A
	 * file which does not exist yet is an empty history.
	 *
	 * Throws on error.
	 */
	void Read(RangeArg range,
		  const std::function<void(const PlayHistoryEntry &)> &f) const;
};
