cmake_minimum_required(VERSION 3.16)
project(corporal-jackie-webos VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# libtorrent 2.0, built static (see scripts/build-libtorrent.sh). Point
# CMAKE_PREFIX_PATH at its install folder.
if(CMAKE_CROSSCOMPILING)
  # The TV's own OpenSSL is older (1.1 on many models): link ours in.
  set(OPENSSL_USE_STATIC_LIBS ON)
endif()
find_package(LibtorrentRasterbar 2.0 REQUIRED)
find_package(Threads REQUIRED)

add_library(cj-engine-core STATIC
  engine/Engine.cpp
  engine/HttpServer.cpp
)
target_include_directories(cj-engine-core PUBLIC engine)
target_link_libraries(cj-engine-core PUBLIC LibtorrentRasterbar::torrent-rasterbar Threads::Threads)
target_compile_options(cj-engine-core PRIVATE -Wall -Wextra)

add_executable(cj-engine engine/main.cpp)
target_link_libraries(cj-engine PRIVATE cj-engine-core)
if(CMAKE_CROSSCOMPILING)
  # One file to copy onto the TV: no libstdc++ of a newer gcc needed there.
  target_link_options(cj-engine PRIVATE -static-libstdc++ -static-libgcc -s -Wl,--as-needed)
  # libatomic is not on every TV: link it in too.
  target_link_libraries(cj-engine PRIVATE ${CMAKE_DL_LIBS} -Wl,--push-state,-Bstatic -latomic -Wl,--pop-state)
endif()

option(CJ_TESTS "Build the tests" ON)
if(CJ_TESTS)
  enable_testing()
  add_executable(engine-tests tests/engine_tests.cpp)
  target_link_libraries(engine-tests PRIVATE cj-engine-core)
  if(CMAKE_CROSSCOMPILING)
    # Run with qemu-arm. Static: qemu cannot start the SDK's old (2.12)
    # dynamic loader, while the same binary runs fine on a TV.
    target_link_options(engine-tests PRIVATE -static)
    add_test(NAME engine-tests COMMAND qemu-arm $<TARGET_FILE:engine-tests>)
  else()
    add_test(NAME engine-tests COMMAND engine-tests)
  endif()
endif()
