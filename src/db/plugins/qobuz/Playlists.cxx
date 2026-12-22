// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#include "Playlists.hxx"
#include "Catalog.hxx"
#include "Names.hxx"
#include "PlaylistWrite.hxx"
#include "input/plugins/QobuzInputPlugin.hxx"
#include "lib/curl/Form.hxx"
#include "util/StringCompare.hxx"
#include "PlaylistError.hxx"

#include <fmt/format.h>
#include <fmt/ranges.h>

#include <algorithm>
#include <stdexcept>

using std::string_view_literals::operator""sv;

static constexpr auto PREFIX = "Qobuz: "sv;
static constexpr auto FAVORITES = "Qobuz Favorites"sv;

/**
 * The maximum number of playlist items modified by one request.
 */
static constexpr std::size_t MAX_ITEMS_PER_REQUEST = 50;

bool
IsQobuzPlaylistName(std::string_view name) noexcept
{
	return name == FAVORITES ||
		(name.starts_with(PREFIX) && name.size() > PREFIX.size());
}

std::vector<std::string>
ListQobuzPlaylists(QobuzCatalog &catalog)
{
	std::vector<std::string> result{std::string{FAVORITES}};

	const auto playlists = catalog.GetPlaylists();
	for (const auto &i : MakeQobuzNames(playlists))
		result.emplace_back(fmt::format("{}{}"sv, PREFIX, i));
	return result;
}

/**
 * @return nullptr if there is no such playlist
 */
static const QobuzPlaylist *
FindPlaylist(std::span<const QobuzPlaylist> playlists,
	     std::string_view name) noexcept
{
	if (!SkipPrefix(name, PREFIX))
		return nullptr;

	const auto names = MakeQobuzNames(playlists);
	const auto i = std::find(names.begin(), names.end(), name);
	return i != names.end()
		? &playlists[std::distance(names.begin(), i)]
		: nullptr;
}

static const QobuzPlaylist &
FindOwnPlaylist(std::span<const QobuzPlaylist> playlists,
		std::string_view name)
{
	const auto *p = FindPlaylist(playlists, name);
	if (p == nullptr)
		throw PlaylistError::NoSuchList();

	if (!p->own)
		throw PlaylistError{PlaylistResult::DENIED,
			"This Qobuz playlist belongs to somebody else"};

	return *p;
}

std::vector<QobuzTrack>
LoadQobuzPlaylist(QobuzCatalog &catalog, std::string_view name)
{
	if (name == FAVORITES)
		return catalog.GetFavoriteTracks();

	const auto playlists = catalog.GetPlaylists();
	const auto *p = FindPlaylist(playlists, name);
	if (p == nullptr)
		throw PlaylistError::NoSuchList();

	return catalog.GetPlaylistTracks(p->id);
}

[[noreturn]]
static void
Submit(QobuzCatalog &catalog, QobuzPlaylistModified &&modified,
       std::string_view id, std::vector<std::string> &&entry_ids,
       std::vector<QobuzWriteStep> &&steps)
{
	auto *client = GetQobuzClient();
	if (client == nullptr)
		throw std::runtime_error{"The Qobuz input plugin is not configured"};

	if (!ScopeAllowPending::IsAllowed())
		throw std::runtime_error{"Can't modify Qobuz playlists now"};

	throw OperationPending{
		std::make_shared<QobuzPlaylistWrite>(catalog.GetEventLoop(), *client,
						     catalog.GetCache(),
						     std::move(modified),
						     id, std::move(entry_ids),
						     std::move(steps)),
	};
}

static QobuzWriteStep
MakeSimpleStep(std::string &&path) noexcept
{
	return {QobuzWriteStep::Type::SIMPLE, std::move(path), {}, {}, 0};
}

static void
CheckNotFavorites(std::string_view name)
{
	if (name == FAVORITES)
		throw PlaylistError{PlaylistResult::DENIED,
			"Not possible with the Qobuz favorites"};
}

void
RenameQobuzPlaylist(QobuzCatalog &catalog,
		    std::string_view from, std::string_view to,
		    QobuzPlaylistModified &&modified)
{
	CheckNotFavorites(from);
	CheckNotFavorites(to);

	if (!IsQobuzPlaylistName(from) || !IsQobuzPlaylistName(to))
		throw PlaylistError{PlaylistResult::BAD_NAME,
			"The names of Qobuz playlists must begin with \"Qobuz: \""};

	const auto playlists = catalog.GetPlaylists();
	const auto &p = FindOwnPlaylist(playlists, from);
	if (FindPlaylist(playlists, to) != nullptr)
		throw PlaylistError{PlaylistResult::LIST_EXISTS,
			"Playlist already exists"};

	const std::string new_name{to.substr(PREFIX.size())};

	/* the description is kept if it is not mentioned */
	std::vector<QobuzWriteStep> steps;
	steps.push_back({
		QobuzWriteStep::Type::RENAME,
		fmt::format("playlist/update?playlist_id={}&{}"sv, p.id,
			    EncodeForm({{"name", new_name}})),
		{}, {}, 0, new_name,
	});
	Submit(catalog, std::move(modified), p.id, {}, std::move(steps));
}

void
DeleteQobuzPlaylist(QobuzCatalog &catalog, std::string_view name,
		    QobuzPlaylistModified &&modified)
{
	CheckNotFavorites(name);

	const auto playlists = catalog.GetPlaylists();
	const auto &p = FindOwnPlaylist(playlists, name);
	if (!catalog.GetPlaylistEntries(p.id).empty())
		throw PlaylistError{PlaylistResult::DENIED,
			"The Qobuz playlist is not empty; clear it first"};

	std::vector<QobuzWriteStep> steps;
	steps.push_back({
		QobuzWriteStep::Type::DELETE,
		fmt::format("playlist/delete?playlist_id={}"sv, p.id),
		{}, {}, 0,
	});
	Submit(catalog, std::move(modified), p.id, {}, std::move(steps));
}

QobuzPlaylistSession::QobuzPlaylistSession(QobuzCatalog &_catalog,
					   std::string_view _name,
					   std::string &&_id,
					   std::vector<std::string> &&_original,
					   std::vector<TidalPlaylistEdit::Item> &&items,
					   bool _is_favorites) noexcept
	:catalog(_catalog), name(_name),
	 id(std::move(_id)),
	 original(std::move(_original)),
	 edit(std::move(items)),
	 is_favorites(_is_favorites)
{
}

std::unique_ptr<QobuzPlaylistSession>
QobuzPlaylistSession::Open(QobuzCatalog &catalog, std::string_view name,
			   Mode mode)
{
	using Ptr = std::unique_ptr<QobuzPlaylistSession>;

	std::vector<std::string> original;
	std::vector<TidalPlaylistEdit::Item> items;

	if (name == FAVORITES) {
		if (mode == Mode::NEW)
			throw PlaylistError{PlaylistResult::LIST_EXISTS,
				"Playlist already exists"};

		for (const auto &i : catalog.GetFavoriteTracks()) {
			const auto track_id = ParseQobuzTrackUri(i.uri);
			original.emplace_back(track_id);
			items.push_back({std::string{track_id}, true});
		}

		return Ptr{new QobuzPlaylistSession(catalog, name, {},
						    std::move(original),
						    std::move(items), true)};
	}

	const auto playlists = catalog.GetPlaylists();
	if (FindPlaylist(playlists, name) == nullptr && mode != Mode::EXISTING)
		return Ptr{new QobuzPlaylistSession(catalog, name, {}, {}, {}, false)};

	if (mode == Mode::NEW)
		throw PlaylistError{PlaylistResult::LIST_EXISTS,
			"Playlist already exists"};

	const auto &p = FindOwnPlaylist(playlists, name);
	for (auto &i : catalog.GetPlaylistEntries(p.id)) {
		original.emplace_back(std::move(i.id));
		items.push_back({std::move(i.track_id), i.visible});
	}

	return Ptr{new QobuzPlaylistSession(catalog, name, std::string{p.id},
					    std::move(original),
					    std::move(items), false)};
}

void
QobuzPlaylistSession::Append(std::span<const std::string> track_ids)
{
	edit.Append(track_ids);
}

void
QobuzPlaylistSession::Insert(std::size_t position,
			     std::span<const std::string> track_ids)
{
	CheckNotFavorites(name);
	edit.Insert(position, track_ids);
}

void
QobuzPlaylistSession::Remove(std::size_t start, std::size_t end)
{
	edit.Remove(start, end);
}

void
QobuzPlaylistSession::Move(std::size_t start, std::size_t end, std::size_t to)
{
	CheckNotFavorites(name);
	edit.Move(start, end, to);
}

void
QobuzPlaylistSession::Clear()
{
	/* too dangerous */
	CheckNotFavorites(name);
	edit.Clear();
}

void
QobuzPlaylistSession::Commit(QobuzPlaylistModified &&modified)
{
	using Type = TidalPlaylistChange::Type;

	auto changes = edit.GetChanges(MAX_ITEMS_PER_REQUEST);
	std::vector<QobuzWriteStep> steps;

	if (is_favorites) {
		for (const auto &i : changes) {
			switch (i.type) {
			case Type::REMOVE:
				{
					/* all REMOVE changes refer to
					   the original items */
					std::vector<std::string> ids;
					for (const auto index : i.indices)
						ids.push_back(original.at(index));

					steps.emplace_back(MakeSimpleStep(MakeQobuzFavoriteRequest(QobuzFavoriteType::TRACK,
												   ids, false)));
				}

				break;

			case Type::MOVE:
				/* not reachable, see Move() */
				break;

			case Type::INSERT:
				steps.emplace_back(MakeSimpleStep(MakeQobuzFavoriteRequest(QobuzFavoriteType::TRACK,
											   i.track_ids, true)));
				break;
			}
		}

		if (steps.empty())
			return;

		Submit(catalog, std::move(modified), {}, {}, std::move(steps));
	}

	if (id.empty())
		steps.push_back({
			QobuzWriteStep::Type::CREATE,
			fmt::format("playlist/create?{}"sv,
				    EncodeForm({
					    {"name", name.substr(PREFIX.size())},
					    {"is_public", "false"},
					    {"is_collaborative", "false"},
				    })),
			{}, {}, 0,
		});

	for (auto &i : changes) {
		switch (i.type) {
		case Type::REMOVE:
			steps.push_back({QobuzWriteStep::Type::REMOVE, {},
					 std::move(i.indices), {}, 0});
			break;

		case Type::MOVE:
			steps.push_back({QobuzWriteStep::Type::MOVE, {},
					 std::move(i.indices), {}, i.position});
			break;

		case Type::INSERT:
			steps.push_back({QobuzWriteStep::Type::INSERT, {}, {},
					 std::move(i.track_ids), i.position});
			break;
		}
	}

	if (!steps.empty())
		Submit(catalog, std::move(modified), id,
		       std::vector{original}, std::move(steps));
}

std::optional<QobuzFavoriteType>
ParseQobuzFavoriteType(std::string_view s) noexcept
{
	if (s == "album"sv)
		return QobuzFavoriteType::ALBUM;
	else if (s == "artist"sv)
		return QobuzFavoriteType::ARTIST;
	else if (s == "track"sv)
		return QobuzFavoriteType::TRACK;
	else
		return std::nullopt;
}

std::string
MakeQobuzFavoriteRequest(QobuzFavoriteType type,
			 std::span<const std::string> ids, bool add) noexcept
{
	std::string_view parameter;

	switch (type) {
	case QobuzFavoriteType::ALBUM:
		parameter = "album_ids"sv;
		break;

	case QobuzFavoriteType::ARTIST:
		parameter = "artist_ids"sv;
		break;

	case QobuzFavoriteType::TRACK:
		parameter = "track_ids"sv;
		break;
	}

	return fmt::format("favorite/{}?{}={}"sv,
			   add ? "create"sv : "delete"sv,
			   parameter, fmt::join(ids, ","sv));
}

std::vector<std::string>
ListQobuzFavorites(QobuzCatalog &catalog, QobuzFavoriteType type)
{
	std::vector<std::string> result;

	switch (type) {
	case QobuzFavoriteType::ALBUM:
		for (auto &i : catalog.GetFavoriteAlbums())
			result.emplace_back(std::move(i.id));
		break;

	case QobuzFavoriteType::ARTIST:
		for (auto &i : catalog.GetFavoriteArtists())
			result.emplace_back(std::move(i.id));
		break;

	case QobuzFavoriteType::TRACK:
		for (const auto &i : catalog.GetFavoriteTracks())
			result.emplace_back(ParseQobuzTrackUri(i.uri));
		break;
	}

	return result;
}

void
SetQobuzFavorite(QobuzCatalog &catalog, QobuzFavoriteType type,
		 std::string_view id, bool add,
		 QobuzPlaylistModified &&modified)
{
	const std::string id_string{id};

	std::vector<QobuzWriteStep> steps;
	steps.emplace_back(MakeSimpleStep(MakeQobuzFavoriteRequest(type, {&id_string, 1}, add)));

	Submit(catalog, std::move(modified), {}, {}, std::move(steps));
}
