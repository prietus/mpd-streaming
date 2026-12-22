db_plugins_sources = [
  '../../PlaylistDatabase.cxx',
  '../Registry.cxx',
  '../Helpers.cxx',
  '../VHelper.cxx',
  '../UniqueTags.cxx',
  'simple/DatabaseSave.cxx',
  'simple/DirectorySave.cxx',
  'simple/Directory.cxx',
  'simple/Song.cxx',
  'simple/SongSort.cxx',
  'simple/Mount.cxx',
  'simple/SimpleDatabasePlugin.cxx',
]

if upnp_dep.found()
  db_plugins_sources += [
    'upnp/UpnpDatabasePlugin.cxx',
    'upnp/Tags.cxx',
    'upnp/SearchCriteria.cxx',
    'upnp/ContentDirectoryService.cxx',
    'upnp/Directory.cxx',
    'upnp/Object.cxx',
  ]
endif

tidal_db_deps = []
if enable_tidal
  db_plugins_sources += [
    'tidal/Cache.cxx',
    'tidal/Catalog.cxx',
    'tidal/Info.cxx',
    'tidal/Names.cxx',
    'tidal/PendingFetch.cxx',
    'tidal/Playlists.cxx',
    'tidal/PlaylistWrite.cxx',
    'tidal/Query.cxx',
    'tidal/TidalDatabasePlugin.cxx',
  ]
  tidal_db_deps += [input_glue_dep, curl_dep, nlohmann_json_dep, song_dep]
endif

qobuz_db_deps = []
if enable_qobuz
  db_plugins_sources += [
    'qobuz/Cache.cxx',
    'qobuz/Catalog.cxx',
    'qobuz/Fetch.cxx',
    'qobuz/Info.cxx',
    'qobuz/Names.cxx',
    'qobuz/PendingFetch.cxx',
    'qobuz/Playlists.cxx',
    'qobuz/PlaylistWrite.cxx',
    'qobuz/Query.cxx',
    'qobuz/QobuzDatabasePlugin.cxx',
  ]
  qobuz_db_deps += [input_glue_dep, curl_dep, nlohmann_json_dep, song_dep]
endif

if enable_tidal or enable_qobuz
  # both edit the playlists of their service with this class
  db_plugins_sources += 'tidal/PlaylistEdit.cxx'
endif

libmpdclient_dep = dependency('libmpdclient', version: '>= 2.15', required: get_option('libmpdclient'))
conf.set('ENABLE_LIBMPDCLIENT', libmpdclient_dep.found())
if libmpdclient_dep.found()
  db_plugins_sources += 'ProxyDatabasePlugin.cxx'
endif

db_plugins = static_library(
  'db_plugins',
  db_plugins_sources,
  include_directories: inc,
  dependencies: [
    upnp_dep,
    tidal_db_deps,
    qobuz_db_deps,
    pcre_dep,
    libmpdclient_dep,
    log_dep,
    zlib_dep,
    protocol_dep,
  ],
)

db_plugins_dep = declare_dependency(
  link_with: db_plugins,
  dependencies: [
    db_api_dep,
    tidal_db_deps,
    qobuz_db_deps,
    storage_api_dep,
    config_dep,
  ],
)
