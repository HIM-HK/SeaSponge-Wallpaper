cmake_minimum_required(VERSION 3.20)
project(SeaSpongeWallpaper LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_executable(海绵动态壁纸 WIN32
    src/main.cpp
    SeaSpongeWallpaper.manifest
)

target_compile_definitions(海绵动态壁纸 PRIVATE UNICODE _UNICODE NOMINMAX)
target_link_libraries(海绵动态壁纸 PRIVATE
    strmiids quartz ole32 oleaut32 shell32 comdlg32 comctl32 advapi32 gdi32 user32
    mfplat mfreadwrite mfuuid mf
)

if(MSVC)
    target_compile_options(海绵动态壁纸 PRIVATE /W4 /O2)
else()
    target_compile_options(海绵动态壁纸 PRIVATE -Wall -Wextra -O2)
endif()

find_program(FFMPEG_EXECUTABLE ffmpeg)
if(FFMPEG_EXECUTABLE)
    add_custom_command(TARGET 海绵动态壁纸 POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${FFMPEG_EXECUTABLE}"
            "$<TARGET_FILE_DIR:海绵动态壁纸>/ffmpeg.exe")
endif()
