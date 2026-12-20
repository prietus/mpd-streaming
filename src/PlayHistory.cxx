// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#include "PlayHistory.hxx"
#include "SongSave.hxx"
#include "TagSave.hxx"
#include "tag/Tag.hxx"
#include "io/BufferedOutputStream.hxx"
#include "io/FileLineReader.hxx"
#include "io/FileOutputStream.hxx"
#include "lib/fmt/AudioFormatFormatter.hxx"
#include "lib/fmt/ExceptionFormatter.hxx"
#include "system/Error.hxx"
#include "util/Domain.hxx"
#include "util/StringAPI.hxx"
#include "util/StringCompare.hxx"
#include "Log.hxx"

#include <cstdlib>
#include <string>

#define PLAY_PREFIX "play: "
#define SONG_END "song_end"

static constexpr Domain play_history_domain("play_history");

/**
 * Has a radio stream gone on to its next song?  Its songs have no
 * duration, and nothing else tells where one ends.
 */
[[gnu::pure]]
static bool
IsNextTitle(const DetachedSong &old_song, const DetachedSong &new_song) noexcept
{
	if (!new_song.GetDuration().IsNegative())
		return false;

	const char *old_title = old_song.GetTag().GetValue(TAG_TITLE);
	const char *new_title = new_song.GetTag().GetValue(TAG_TITLE);
	return old_title != nullptr && new_title != nullptr &&
		!StringIsEqual(old_title, new_title);
}

std::optional<PlayHistoryEntry>
PlayTracker::Finish(std::chrono::steady_clock::time_point steady_now) noexcept
{
	if (!current)
		return std::nullopt;

	auto c = std::move(*current);
	current.reset();

	if (c.since)
		c.played += steady_now - *c.since;

	if (c.played < MIN_PLAYED)
		return std::nullopt;

	c.song->SetAudioFormat(c.audio_format);

	return PlayHistoryEntry{
		c.start,
		std::chrono::duration_cast<std::chrono::milliseconds>(c.played),
		std::move(*c.song),
	};
}

std::optional<PlayHistoryEntry>
PlayTracker::Update(const DetachedSong *song, unsigned id, bool started,
		    bool playing, const AudioFormat &audio_format,
		    std::chrono::steady_clock::time_point steady_now,
		    std::chrono::system_clock::time_point system_now) noexcept
{
	std::optional<PlayHistoryEntry> ended;

	if (current &&
	    (song == nullptr || started || current->id != id ||
	     IsNextTitle(*current->song, *song)))
		ended = Finish(steady_now);

	if (song == nullptr)
		return ended;

	if (!current)
		current.emplace(Current{
			std::make_unique<DetachedSong>(*song),
			id, system_now,
		});
	else
		/* its tags may have been completed meanwhile */
		current->song = std::make_unique<DetachedSong>(*song);

	if (audio_format.IsDefined())
		current->audio_format = audio_format;

	if (playing) {
		if (!current->since)
			current->since = steady_now;
	} else if (current->since) {
		current->played += steady_now - *current->since;
		current->since.reset();
	}

	return ended;
}

void
PlayHistory::Append(const PlayHistoryEntry &entry) const
{
	FileOutputStream fos{path, FileOutputStream::Mode::APPEND_OR_CREATE};

	{
		/* one entry is written at once, so that a crash
		   leaves no half of it */
		BufferedOutputStream os{fos};

		os.Fmt(PLAY_PREFIX "{} {}\n",
		       std::chrono::system_clock::to_time_t(entry.start),
		       entry.played.count());
		os.Fmt(SONG_BEGIN "{}\n", entry.song.GetURI());
		tag_save(os, entry.song.GetTag());
		if (const auto &f = entry.song.GetAudioFormat(); f.IsDefined())
			os.Fmt("Format: {}\n", f);
		os.Write(SONG_END "\n");

		os.Flush();
	}

	fos.Commit();
}

void
PlayHistory::Read(RangeArg range,
		  const std::function<void(const PlayHistoryEntry &)> &f) const
try {
	FileLineReader file{path};

	unsigned i = 0;
	char *line = file.ReadLine();
	while (i < range.end && line != nullptr) {
		const char *p = StringAfterPrefix(line, PLAY_PREFIX);
		if (p == nullptr) {
			/* a line of an entry which is skipped, or one
			   from a newer version */
			line = file.ReadLine();
			continue;
		}

		const unsigned index = i++;
		if (index < range.start) {
			line = file.ReadLine();
			continue;
		}

		char *endptr;
		const auto start = std::strtoll(p, &endptr, 10);
		const auto played = std::strtoll(endptr, nullptr, 10);

		line = file.ReadLine();
		const char *uri = line != nullptr
			? StringAfterPrefix(line, SONG_BEGIN)
			: nullptr;
		if (uri == nullptr) {
			/* a broken entry must not hide the others;
			   this line may be the first one of the next
			   entry */
			FmtWarning(play_history_domain,
				   "Entry {} of the history has no song", index);
			continue;
		}

		try {
			/* the URI points into the buffer of the
			   reader, which song_load() uses */
			const std::string uri_copy{uri};
			f({
				std::chrono::system_clock::from_time_t(start),
				std::chrono::milliseconds{played},
				song_load(file, uri_copy.c_str()),
			});
		} catch (const std::system_error &) {
			throw;
		} catch (...) {
			FmtWarning(play_history_domain,
				   "Entry {} of the history is broken: {}",
				   index, std::current_exception());
		}

		line = file.ReadLine();
	}
} catch (const std::system_error &e) {
	if (!IsFileNotFound(e))
		throw;
}
