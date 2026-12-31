cmake_minimum_required(VERSION 3.20)
project(MTQuickTransfer VERSION 1.0.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/Release")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/Release")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/Release")

if(MSVC)
    add_compile_options(/utf-8 /W3 /EHsc /permissive- /Zc:__cplusplus)
    add_compile_definitions(
        UNICODE _UNICODE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _WIN32_WINNT=0x0A00
        SECURITY_WIN32
    )
endif()

# Core static library shared by main app and helper tools
add_library(mtqt_core STATIC
    src/core/protocol.cpp
    src/core/gzip_util.cpp
    src/core/schannel_tls.cpp
    src/core/discovery.cpp
    src/core/transfer.cpp
    src/core/qr_codec.cpp
    src/core/ipc.cpp
)
target_include_directories(mtqt_core PUBLIC src)
target_link_libraries(mtqt_core PUBLIC
    ws2_32
    iphlpapi
    secur32
    crypt32
    ncrypt
    bcrypt
    windowscodecs
    ole32
    shell32
    shlwapi
    advapi32
)

# Main GUI + Tray + Drop Window + CLI executable
add_executable(MTQuickTransfer WIN32
    src/app/main.cpp
    src/app/theme.cpp
    src/app/qr_capture.cpp
    src/app/drop_window.cpp
    src/app/quick_flyout.cpp
    src/app/receive_ui.cpp
    src/app/transfer_dialog.cpp
    src/app/main_window.cpp
    src/app/app.rc
    src/app/app.manifest
)
set_source_files_properties(src/app/app.rc PROPERTIES COMPILE_OPTIONS "/c65001")
target_include_directories(MTQuickTransfer PRIVATE src)
target_link_libraries(MTQuickTransfer PRIVATE
    mtqt_core
    d2d1
    dwrite
    dwmapi
    comctl32
    comdlg32
    gdi32
    user32
    ole32
    oleaut32
    uuid
    shell32
    shlwapi
    uxtheme
    mfplat
    mf
    mfreadwrite
    mfuuid
)

# Windows Explorer Context Menu Shell Extension COM DLL (IShellExtInit + IContextMenu3 + IExplorerCommand)
add_library(MTQuickTransferShellExt SHARED
    src/shellext/shellext.cpp
    src/shellext/shellext.def
)
target_include_directories(MTQuickTransferShellExt PRIVATE src)
target_link_libraries(MTQuickTransferShellExt PRIVATE
    ole32
    oleaut32
    uuid
    shell32
    shlwapi
    user32
    gdi32
    advapi32
    comctl32
)
set_target_properties(MTQuickTransferShellExt PROPERTIES
    PREFIX ""
    OUTPUT_NAME "MTQuickTransferShellExt"
)
