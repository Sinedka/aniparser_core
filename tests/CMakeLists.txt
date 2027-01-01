find_package(GTest CONFIG REQUIRED)
include(GoogleTest)

add_executable(video_serialization_checks video_serialization_checks.cpp)
target_link_libraries(video_serialization_checks PRIVATE server GTest::gtest_main)

add_executable(aniparser_checks regression_tests.cpp)
target_link_libraries(aniparser_checks PRIVATE server GTest::gtest)

gtest_discover_tests(video_serialization_checks WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" PROPERTIES TIMEOUT 30 LABELS offline)
gtest_discover_tests(aniparser_checks WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" PROPERTIES TIMEOUT 30 LABELS offline)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(ipc_server_checks ipc_server_checks.cpp)
  target_link_libraries(ipc_server_checks PRIVATE server GTest::gtest_main)
  gtest_discover_tests(ipc_server_checks WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" PROPERTIES TIMEOUT 15 LABELS ipc)

  find_package(nlohmann_json CONFIG REQUIRED)
  add_executable(tui_client_checks tui_client_checks.cpp)
  target_link_libraries(tui_client_checks PRIVATE nlohmann_json::nlohmann_json GTest::gtest_main)
  gtest_discover_tests(tui_client_checks WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" PROPERTIES TIMEOUT 10 LABELS ipc)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  find_package(Python3 QUIET COMPONENTS Interpreter)
  find_program(FFMPEG_EXECUTABLE ffmpeg)
  find_program(FFPROBE_EXECUTABLE ffprobe)
  if(Python3_Interpreter_FOUND AND FFMPEG_EXECUTABLE AND FFPROBE_EXECUTABLE)
    add_test(NAME Downloads.OfflinePlayback
             COMMAND "${Python3_EXECUTABLE}" tests/downloads_ipc.py --build "${PROJECT_BINARY_DIR}"
             WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")
    set_tests_properties(Downloads.OfflinePlayback PROPERTIES TIMEOUT 60 LABELS ipc)
  endif()
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND Python3_Interpreter_FOUND)
  add_test(NAME Storage.WindowAndProgress
           COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/storage_edits.py"
                   --build "${PROJECT_BINARY_DIR}")
  set_tests_properties(Storage.WindowAndProgress PROPERTIES TIMEOUT 60 LABELS ipc)
  if(ANIPARSER_SYNC_TEST)
    add_test(NAME Sync.InterruptBlockedTransport
             COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/sync_shutdown.py"
                     --build "${PROJECT_BINARY_DIR}")
    set_tests_properties(Sync.InterruptBlockedTransport PROPERTIES TIMEOUT 20 LABELS ipc)
  endif()
endif()

add_executable(adaptive_cache_tests adaptive_cache.cpp)
target_link_libraries(adaptive_cache_tests PRIVATE aniparser_cache GTest::gtest_main)
gtest_discover_tests(adaptive_cache_tests PROPERTIES TIMEOUT 60 LABELS offline)
