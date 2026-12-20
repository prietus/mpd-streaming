// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#include "PlayHistory.hxx"
#include "fs/FileSystem.hxx"
#include "pcm/AudioFormat.hxx"
#include "tag/Builder.hxx"
#include "tag/Tag.hxx"

#include <gtest/gtest.h>

#include <stdio.h>

#include <string>
#include <vector>

using std::chrono_literals::operator""s;
using std::chrono_literals::operator""ms;

static DetachedSong
MakeSong(const char *uri, const char *title, int duration_s=200)
{
	TagBuilder tag;
	tag.AddItem(TAG_TITLE, title);
	tag.AddItem(TAG_GENRE, "Jazz");
	if (duration_s >= 0)
		tag.SetDuration(SignedSongTime::FromS(duration_s));

	DetachedSong song{uri};
	song.SetTag(tag.Commit());
	return song;
}

static constexpr AudioFormat cd{44100, SampleFormat::S16, 2};
static constexpr AudioFormat hires{96000, SampleFormat::S24_P32, 2};

/**
 * A clock which goes on only when the test says so.
 */
struct Clock {
	std::chrono::steady_clock::time_point steady{1000s};
	std::chrono::system_clock::time_point system =
		std::chrono::system_clock::from_time_t(1800000000);

	void operator+=(std::chrono::milliseconds d) noexcept {
		steady += d;
		system += d;
	}
};

TEST(PlayHistory, Tracker)
{
	PlayTracker tracker;
	Clock clock;

	const auto a = MakeSong("a.flac", "A");
	const auto b = MakeSong("tidal://track/1", "B");

	const auto update = [&](const DetachedSong *song, unsigned id,
				bool started, bool playing,
				AudioFormat f=AudioFormat::Undefined()){
		return tracker.Update(song, id, started, playing, f,
				      clock.steady, clock.system);
	};

	/* nothing plays: nothing ends */
	EXPECT_FALSE(update(nullptr, 0, false, false));

	/* the decoder tells the format a moment after the song has
	   started; more events while it plays change nothing */
	EXPECT_FALSE(update(&a, 1, false, true));
	clock += 100ms;
	EXPECT_FALSE(update(&a, 1, false, true, cd));
	clock += 59900ms;

	/* a pause does not count */
	EXPECT_FALSE(update(&a, 1, false, false, cd));
	clock += 3600s;
	EXPECT_FALSE(update(&a, 1, false, true, cd));
	clock += 30s;

	/* the next song starts; the format is still the one of the
	   song before for a moment, then unknown, then the new one */
	const auto first_start = std::chrono::system_clock::from_time_t(1800000000);
	auto ended = update(&b, 2, true, true, AudioFormat::Undefined());
	ASSERT_TRUE(ended);
	EXPECT_EQ(std::string_view{ended->song.GetURI()}, "a.flac");
	EXPECT_EQ(ended->start, first_start);
	EXPECT_EQ(ended->played, 90s);
	EXPECT_EQ(ended->song.GetAudioFormat(), cd);
	EXPECT_FALSE(update(&b, 2, false, true, hires));
	clock += 10s;

	/* the user chooses another song: no song "started" by
	   itself, but the id in the queue is another */
	ended = update(&a, 1, false, true, AudioFormat::Undefined());
	ASSERT_TRUE(ended);
	EXPECT_EQ(std::string_view{ended->song.GetURI()}, "tidal://track/1");
	EXPECT_EQ(ended->played, 10s);
	EXPECT_EQ(ended->song.GetAudioFormat(), hires);
	EXPECT_EQ(ended->start, first_start + 3690s);

	/* skipped at once: not worth an entry */
	clock += 400ms;
	EXPECT_FALSE(update(&b, 2, false, true));
	clock += 5s;

	/* the same song again ("repeat" with "single") */
	ended = update(&b, 2, true, true, hires);
	ASSERT_TRUE(ended);
	EXPECT_EQ(ended->played, 5s);
	clock += 7s;

	/* stopped */
	ended = update(nullptr, 0, false, false);
	ASSERT_TRUE(ended);
	EXPECT_EQ(ended->played, 7s);
	EXPECT_FALSE(update(nullptr, 0, false, false));
}

TEST(PlayHistory, Radio)
{
	PlayTracker tracker;
	Clock clock;

	const auto update = [&](const DetachedSong &song){
		return tracker.Update(&song, 1, false, true, cd,
				      clock.steady, clock.system);
	};

	/* a stream gets its first title after a moment, and a new
	   one with each song */
	const char *const uri = "http://example.com/radio";
	EXPECT_FALSE(update(DetachedSong{uri}));
	clock += 2s;
	EXPECT_FALSE(update(MakeSong(uri, "One", -1)));
	clock += 180s;

	auto ended = update(MakeSong(uri, "Two", -1));
	ASSERT_TRUE(ended);
	EXPECT_STREQ(ended->song.GetTag().GetValue(TAG_TITLE), "One");
	EXPECT_EQ(ended->played, 182s);
	clock += 60s;
	EXPECT_FALSE(update(MakeSong(uri, "Two", -1)));

	/* a file whose title is corrected does not end */
	PlayTracker file_tracker;
	EXPECT_FALSE(file_tracker.Update(&static_cast<const DetachedSong &>(MakeSong("a.flac", "A")),
					 1, false, true, cd,
					 clock.steady, clock.system));
	clock += 5s;
	EXPECT_FALSE(file_tracker.Update(&static_cast<const DetachedSong &>(MakeSong("a.flac", "A (Live)")),
					 1, false, true, cd,
					 clock.steady, clock.system));
}

TEST(PlayHistory, File)
{
	const std::string name = testing::TempDir() + "TestPlayHistory.history";
	const auto path = AllocatedPath::FromFS(name.c_str());
	remove(name.c_str());

	const PlayHistory history{AllocatedPath{path}};

	const auto read = [&history](RangeArg range){
		std::vector<std::string> result;
		history.Read(range, [&result](const PlayHistoryEntry &e){
			const char *title = e.song.GetTag().GetValue(TAG_TITLE);
			result.emplace_back(std::string{e.song.GetURI()} + "|" +
					    (title != nullptr ? title : "") + "|" +
					    std::to_string(std::chrono::system_clock::to_time_t(e.start)) + "|" +
					    std::to_string(e.played.count()));
		});
		return result;
	};

	/* no file yet */
	EXPECT_TRUE(read(RangeArg::All()).empty());

	const auto t0 = std::chrono::system_clock::from_time_t(1800000000);
	for (unsigned i = 0; i < 5; ++i) {
		auto song = MakeSong(i == 3 ? "tidal://track/3" : "a.flac",
				     i == 3 ? "Three: with a colon" : "A");
		if (i == 3)
			song.SetAudioFormat(hires);
		history.Append({t0 + std::chrono::seconds{i * 100},
				std::chrono::milliseconds{1500 + i},
				std::move(song)});
	}

	const auto all = read(RangeArg::All());
	ASSERT_EQ(all.size(), 5u);
	EXPECT_EQ(all[0], "a.flac|A|1800000000|1500");
	EXPECT_EQ(all[3], "tidal://track/3|Three: with a colon|1800000300|1503");

	EXPECT_EQ(read(RangeArg{3, 4}), std::vector<std::string>{all[3]});
	EXPECT_EQ(read(RangeArg::OpenEnded(4)), std::vector<std::string>{all[4]});
	EXPECT_TRUE(read(RangeArg::OpenEnded(5)).empty());
	EXPECT_EQ(read(RangeArg{0, 2}).size(), 2u);

	/* everything of the song is there again */
	history.Read(RangeArg::Single(3), [](const PlayHistoryEntry &e){
		EXPECT_EQ(e.song.GetAudioFormat(), hires);
		EXPECT_STREQ(e.song.GetTag().GetValue(TAG_GENRE), "Jazz");
		EXPECT_EQ(e.song.GetDuration(), SignedSongTime::FromS(200));
	});

	/* a broken entry, e.g. after a full disk, does not hide the
	   ones around it */
	{
		FILE *file = fopen(name.c_str(), "a");
		ASSERT_NE(file, nullptr);
		fputs("play: 1800000500 2000\n"
		      "play: 1800000600 2000\n"
		      "song_begin: b.flac\n"
		      "no colon here\n"
		      "song_end\n"
		      "play: 1800000700 2000\n"
		      "song_begin: c.flac\n"
		      "Title: C\n"
		      "song_end\n", file);
		fclose(file);
	}

	const auto after = read(RangeArg::All());
	ASSERT_EQ(after.size(), 6u);
	EXPECT_EQ(after[5], "c.flac|C|1800000700|2000");
	EXPECT_EQ(read(RangeArg{7, 8}), std::vector<std::string>{after[5]});

	remove(name.c_str());
}
