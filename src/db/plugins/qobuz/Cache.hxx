// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#pragma once

#include <chrono>
#include <cstddef>
#include <exception>
#include <map>
#include <span>
#include <string>
#include <string_view>

struct QobuzFetchResult;

/**
 * Caches responses from Qobuz.
 *
 * This class is not thread-safe.
 */
class QobuzResponseCache {
	using Clock = std::chrono::steady_clock;

public:
	struct Item {
		/**
		 * The response body: JSON or an image.
		 */
		std::string body;

		/**
		 * If this is set, then the request has failed.
		 * Errors are remembered for a short time, because a
		 * command which was suspended to wait for this
		 * response needs to see it when it is repeated.
		 */
		std::exception_ptr error;

		Clock::time_point expires;
	};

private:
	const std::size_t max_size;

	std::map<std::string, Item, std::less<>> map;

	/**
	 * The total size of all response bodies.
	 */
	std::size_t size = 0;

public:
	explicit QobuzResponseCache(std::size_t _max_size) noexcept
		:max_size(_max_size) {}

	void Clear() noexcept {
		map.clear();
		size = 0;
	}

	/**
	 * Discard all items whose path begins with the given string,
	 * because they may be obsolete.  This invalidates all
	 * pointers returned by Find().
	 */
	void Forget(std::string_view prefix) noexcept;

	/**
	 * @return nullptr if there is no such item or if it has
	 * expired
	 */
	[[gnu::pure]]
	const Item *Find(std::string_view path,
			 Clock::time_point now) const noexcept;

	/**
	 * Make room for new items of the given total size, so the
	 * following Put() calls do not evict each other's items.
	 * This may invalidate all pointers returned by Find().
	 */
	void MakeRoom(std::size_t n) noexcept {
		if (size + n > max_size)
			Clear();
	}

	/**
	 * Add or replace an item.  This may invalidate all pointers
	 * returned by Find().
	 */
	void Put(const std::string &path, QobuzFetchResult &&result,
		 Clock::time_point now) noexcept;

	/**
	 * Add or replace several items.
	 *
	 * @param results one for each path; they are moved away
	 */
	void Put(std::span<const std::string> paths,
		 std::span<QobuzFetchResult> results,
		 Clock::time_point now) noexcept;
};
