add_subdirectory(cache)

add_library(core STATIC
    core.cpp
    episode_alerts.cpp
    app_settings.cpp
    task_pool.cpp
    anime_service.cpp
    downloads.cpp
    media_process.cpp
    media_process.hpp
    search_feed.cpp
    history.cpp
    collection_changes.cpp
)

target_sources(core
    PUBLIC
        FILE_SET HEADERS
        BASE_DIRS .
        FILES core.hpp callback_queue.hpp download_progress.hpp
)

target_include_directories(core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(core PUBLIC api aniparser_cache)

target_sources(core PRIVATE account_manager.cpp account_manager.hpp sync_engine.cpp sync_engine.hpp)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(SECRET REQUIRED IMPORTED_TARGET libsecret-1)
  target_link_libraries(core PRIVATE PkgConfig::SECRET)
elseif(WIN32)
  target_link_libraries(core PRIVATE advapi32)
endif()
option(ANIPARSER_SYNC_TEST "Allow disposable test backend override" OFF)
if(ANIPARSER_SYNC_TEST)
  target_compile_definitions(core PRIVATE ANIPARSER_SYNC_TEST)
endif()
add_subdirectory(policy)
