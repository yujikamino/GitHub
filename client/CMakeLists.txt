cmake_minimum_required(VERSION 3.20)
project(RemoteDesktopClient CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Windows subsystem (no console window)
add_executable(remote_desktop WIN32 main.cpp)

# Link required Windows SDK libraries (all built-in, no vcpkg needed)
target_link_libraries(remote_desktop PRIVATE
    winhttp          # WinHTTP WebSocket
    windowscodecs    # WIC (JPEG decode)
    gdi32            # GDI (StretchBlt, CreateDIBSection)
    user32           # Win32 window, clipboard
    ole32            # COM (CoCreateInstance for WIC)
    shlwapi          # SHCreateMemStream
)

# Minimum Windows 10 target (for AddClipboardFormatListener, modern WinHTTP)
target_compile_definitions(remote_desktop PRIVATE
    WINVER=0x0A00
    _WIN32_WINNT=0x0A00
    UNICODE
    _UNICODE
)

# MSVC specific options
if(MSVC)
    target_compile_options(remote_desktop PRIVATE /W3 /WX- /utf-8)
    # Use static CRT to avoid redistributable dependency
    set_property(TARGET remote_desktop PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

# Output to bin/ directory
set_target_properties(remote_desktop PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
