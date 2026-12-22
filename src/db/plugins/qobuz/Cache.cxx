// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#include "Cache.hxx"
#include "Fetch.hxx"

using std::string_view_literals::operator""sv;

/**
 * The user's collection, the featured lists and search results may
 * change any time, but albums and tracks do not.
 */
static constexpr std::chrono::minutes SHORT_EXPIRY{10};
static constexpr std::chrono::hours LONG_EXPIRY{24};

/**
 * This must be long enough for a suspended command to finish.
 */
static constexpr std::chrono::seconds ERROR_EXPIRY{30};

[[gnu::pure]]
static std::chrono::steady_clock::duration
GetExpiry(std::string_view path, const QobuzFetchResult &result) noexcept
{
	if (result.error)
		return ERROR_EXPIRY;

	if (IsQobuzImageUrl(path) ||
	    path.starts_with("album/get?"sv) ||
	    path.starts_with("track/get?"sv) ||
	    path.starts_with("artist/getReleasesList?"sv))
		return LONG_EXPIRY;

	return SHORT_EXPIRY;
}

void
QobuzResponseCache::Forget(std::string_view prefix) noexcept
{
	for (auto i = map.lower_bound(prefix);
	     i != map.end() && std::string_view{i->first}.starts_with(prefix);) {
		size -= i->second.body.size();
		i = map.erase(i);
	}
}

const QobuzResponseCache::Item *
QobuzResponseCache::Find(std::string_view path,
			 Clock::time_point now) const noexcept
{
	const auto i = map.find(path);
	return i != map.end() && now < i->second.expires
		? &i->second
		: nullptr;
}

void
QobuzResponseCache::Put(const std::string &path, QobuzFetchResult &&result,
			Clock::time_point now) noexcept
{
	if (size + result.body.size() > max_size)
		Clear();

	const auto expires = now + GetExpiry(path, result);

	auto &item = map[path];
	size -= item.body.size();

	item.body = std::move(result.body);
	item.error = std::move(result.error);
	item.expires = expires;

	size += item.body.size();
}

void
QobuzResponseCache::Put(std::span<const std::string> paths,
			std::span<QobuzFetchResult> results,
			Clock::time_point now) noexcept
{
	std::size_t total = 0;
	for (const auto &i : results)
		total += i.body.size();

	MakeRoom(total);

	for (std::size_t i = 0; i < paths.size(); ++i)
		Put(paths[i], std::move(results[i]), now);
}
