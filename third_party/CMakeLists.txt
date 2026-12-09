# 直接构建 Scintilla 和 Lexilla 源码；QWindowKit 沿用上游 CMake。

# ---- Scintilla（Qt 平台层 ScintillaEditBase）----
file(GLOB SCINTILLA_SOURCES CONFIGURE_DEPENDS scintilla/src/*.cxx)
add_library(scintilla_qt STATIC
    ${SCINTILLA_SOURCES}
    scintilla/qt/ScintillaEditBase/PlatQt.cpp
    scintilla/qt/ScintillaEditBase/ScintillaQt.cpp
    scintilla/qt/ScintillaEditBase/ScintillaEditBase.cpp
    scintilla/qt/ScintillaEditBase/ScintillaQt.h
    scintilla/qt/ScintillaEditBase/ScintillaEditBase.h)
set_target_properties(scintilla_qt PROPERTIES AUTOMOC ON)
# ScintillaEditBase.h 会包含 src/ 下的头文件，所以 src 也须公开
target_include_directories(scintilla_qt PUBLIC scintilla/include scintilla/src scintilla/qt/ScintillaEditBase)
# 静态链接：EXPORT_IMPORT_API 置空，否则头文件默认 dllimport
target_compile_definitions(scintilla_qt PUBLIC SCINTILLA_QT=1 EXPORT_IMPORT_API=
    PRIVATE _CRT_SECURE_NO_DEPRECATE=1)
# Scintilla 的 Qt 平台层用 QTextCodec 处理非 UTF-8 码页，Qt 6 中位于 Core5Compat
target_link_libraries(scintilla_qt PUBLIC Qt6::Widgets PRIVATE Qt6::Core5Compat)

# ---- Lexilla（全部词法器，静态链接）----
file(GLOB LEXILLA_SOURCES CONFIGURE_DEPENDS lexilla/lexlib/*.cxx lexilla/lexers/*.cxx)
add_library(lexilla STATIC ${LEXILLA_SOURCES} lexilla/src/Lexilla.cxx)
target_include_directories(lexilla
    PUBLIC lexilla/include
    PRIVATE lexilla/lexlib scintilla/include)
target_compile_definitions(lexilla PRIVATE LEXILLA_NO_EXPORT _CRT_SECURE_NO_DEPRECATE=1)

# ---- QWindowKit（无边框窗口，静态）----
set(QWINDOWKIT_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(QWINDOWKIT_BUILD_WIDGETS ON CACHE BOOL "" FORCE)
set(QWINDOWKIT_BUILD_QUICK OFF CACHE BOOL "" FORCE)
set(QWINDOWKIT_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(QWINDOWKIT_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_Declare(QWindowKit
    GIT_REPOSITORY https://github.com/stdware/qwindowkit.git
    GIT_TAG 35e88f3655720ed0537c7dd1dde243bf4a70c94c
    GIT_SUBMODULES_RECURSE TRUE)
FetchContent_MakeAvailable(QWindowKit)
