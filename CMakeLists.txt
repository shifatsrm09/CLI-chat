cmake_minimum_required(VERSION 3.24)
project(glu LANGUAGES C CXX RC)
include(FetchContent)
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
set(BUILD_SHARED_LIBS OFF)
set(BUILD_EXAMPLES OFF)
FetchContent_Declare(miniz
    URL https://codeload.github.com/richgel999/miniz/tar.gz/refs/tags/3.0.2
    URL_HASH SHA256=c4b4c25a4eb81883448ff8924e6dba95c800094a198dc9ce66a292ac2ef8e018)
FetchContent_MakeAvailable(miniz)
file(DOWNLOAD https://raw.githubusercontent.com/nlohmann/json/v3.11.3/single_include/nlohmann/json.hpp
    "${CMAKE_CURRENT_BINARY_DIR}/json.hpp"
    EXPECTED_HASH SHA256=9bea4c8066ef4a1c206b2be5a36302f8926f7fdc6087af5d20b417d0cf103ea6)
add_executable(glu WIN32 glu.cpp glu.rc)
target_compile_features(glu PRIVATE cxx_std_17)
target_include_directories(glu PRIVATE "${CMAKE_CURRENT_BINARY_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(glu PRIVATE miniz winhttp crypt32 bcrypt shell32 ole32 comdlg32)
if(MINGW)
    target_link_options(glu PRIVATE -static -s)
endif()
install(TARGETS glu RUNTIME DESTINATION . COMPONENT Desktop)
