cmake_minimum_required(VERSION 3.16)

if(CMAKE_HOST_APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    if(NOT CMAKE_OSX_ARCHITECTURES)
        set(CMAKE_OSX_ARCHITECTURES "arm64" CACHE STRING "Target architecture")
    endif()
    if(NOT CMAKE_OSX_DEPLOYMENT_TARGET)
        set(CMAKE_OSX_DEPLOYMENT_TARGET "13.0" CACHE STRING "Minimum macOS deployment version")
    endif()
endif()

project(Raw2DDManager VERSION 0.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_AUTOMOC ON)

if(APPLE)
    # macOS 15 / Xcode 16+ SDK removed AGL.framework; predefine WrapOpenGL::WrapOpenGL with OpenGL::GL only so FindWrapOpenGL never passes -framework AGL
    find_library(_MAC_AGL_FW NAMES AGL)
    if(NOT _MAC_AGL_FW AND NOT TARGET WrapOpenGL::WrapOpenGL)
        find_package(OpenGL QUIET)
        if(TARGET OpenGL::GL)
            add_library(WrapOpenGL::WrapOpenGL INTERFACE IMPORTED)
            target_link_libraries(WrapOpenGL::WrapOpenGL INTERFACE OpenGL::GL)
            set(WrapOpenGL_FOUND TRUE CACHE BOOL "OpenGL target without removed AGL.framework" FORCE)
        endif()
    endif()
endif()

find_package(Qt6 REQUIRED COMPONENTS Widgets)
find_package(ZLIB REQUIRED)

set(APP_SOURCES
    src/main.cpp
    src/I18n.cpp
    src/I18nQt.cpp
    src/Utils.cpp
    src/ZipArchive.cpp
    src/HfeEngine.cpp
    src/Fat12Engine.cpp
    src/Dialogs.cpp
    src/VfdTreeWidget.cpp
    src/Fat12TreeWidget.cpp
    src/MainWindow.cpp
    include/Constants.h
    include/Cp932Table.h
    include/I18n.h
    include/I18nQt.h
    include/Utils.h
    include/ZipArchive.h
    include/HfeEngine.h
    include/Fat12Engine.h
    include/DeviceIo.h
    include/Dialogs.h
    include/VfdTreeWidget.h
    include/Fat12TreeWidget.h
    include/MainWindow.h
)

if(WIN32)
    enable_language(RC)
    if(MINGW AND NOT CMAKE_RC_FLAGS MATCHES "--use-temp-file")
        string(APPEND CMAKE_RC_FLAGS " --use-temp-file")
    endif()
    set_source_files_properties(win/app.rc PROPERTIES
        OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/win/app.manifest"
    )
    list(APPEND APP_SOURCES src/DeviceIo_win.cpp win/app.rc)
    add_executable(Raw2DDManager WIN32 ${APP_SOURCES})
    target_compile_definitions(Raw2DDManager PRIVATE QT_NO_KEYWORDS NOMINMAX UNICODE _UNICODE _WIN32_WINNT=0x0A00 WINVER=0x0A00)
    target_include_directories(Raw2DDManager PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include" "${CMAKE_CURRENT_SOURCE_DIR}/win")
    target_link_libraries(Raw2DDManager PRIVATE Qt6::Widgets ZLIB::ZLIB shell32 advapi32 setupapi cfgmgr32)
elseif(APPLE)
    list(APPEND APP_SOURCES src/DeviceIo_mac.cpp)
    add_executable(Raw2DDManager MACOSX_BUNDLE ${APP_SOURCES})
    set_target_properties(Raw2DDManager PROPERTIES
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/mac/Info.plist"
        OUTPUT_NAME "Raw2DDManager"
    )
    target_compile_definitions(Raw2DDManager PRIVATE QT_NO_KEYWORDS _FILE_OFFSET_BITS=64)
    target_include_directories(Raw2DDManager PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_link_libraries(Raw2DDManager PRIVATE Qt6::Widgets ZLIB::ZLIB "-framework DiskArbitration" "-framework IOKit" "-framework CoreFoundation")
    target_link_options(Raw2DDManager PRIVATE "LINKER:-headerpad_max_install_names")
else()
    list(APPEND APP_SOURCES src/DeviceIo_linux.cpp)
    add_executable(Raw2DDManager ${APP_SOURCES})
    set_target_properties(Raw2DDManager PROPERTIES
        BUILD_WITH_INSTALL_RPATH TRUE
        INSTALL_RPATH "$ORIGIN/lib"
        INSTALL_RPATH_USE_LINK_PATH FALSE
    )
    target_compile_definitions(Raw2DDManager PRIVATE QT_NO_KEYWORDS _FILE_OFFSET_BITS=64)
    target_include_directories(Raw2DDManager PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_link_libraries(Raw2DDManager PRIVATE Qt6::Widgets ZLIB::ZLIB)
    target_link_options(Raw2DDManager PRIVATE "LINKER:--disable-new-dtags")
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang|AppleClang")
    target_compile_options(Raw2DDManager PRIVATE -Wall -Wextra)
elseif(MSVC)
    target_compile_options(Raw2DDManager PRIVATE /utf-8 /W4)
endif()
