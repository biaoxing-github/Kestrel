cmake_minimum_required(VERSION 3.24)
project(kestrel VERSION 0.1.1 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

if(MSVC)
    # 源码含中文注释；Rust staticlib 只链接 release CRT（/MD），这里统一，避免 Debug 下 /MDd 混用
    add_compile_options(/utf-8 /permissive-)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")
endif()

find_package(Qt6 6.8 REQUIRED COMPONENTS Widgets Svg Core5Compat Network)
qt_standard_project_setup()

# ---- Rust 核心（Corrosion + cxx）----
include(FetchContent)
FetchContent_Declare(Corrosion
    GIT_REPOSITORY https://github.com/corrosion-rs/corrosion.git
    GIT_TAG v0.6.1)
FetchContent_MakeAvailable(Corrosion)

corrosion_import_crate(MANIFEST_PATH core/Cargo.toml CRATES kestrel_core CRATE_TYPES staticlib)
corrosion_add_cxxbridge(kestrel_bridge CRATE kestrel_core FILES bridge.rs)
# 生成的 bridge.cc 需要找到 core/Waker.h
target_include_directories(kestrel_bridge PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/app)

# ---- 三方 C++ ----
add_subdirectory(third_party)

# ---- 主程序 ----
file(GLOB_RECURSE APP_SOURCES CONFIGURE_DEPENDS app/*.cpp app/*.h)
list(REMOVE_ITEM APP_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/app/main.cpp ${CMAKE_CURRENT_SOURCE_DIR}/app/SelfTest.cpp)
# 产品与真实恢复子进程复用同一组对象；夹具驱动不进入产品入口。
add_library(kestrel_app OBJECT ${APP_SOURCES} app/resources/app.qrc)
target_include_directories(kestrel_app PUBLIC app)
target_compile_definitions(kestrel_app PUBLIC KESTREL_VERSION="${PROJECT_VERSION}")
target_link_libraries(kestrel_app PUBLIC
    Qt6::Widgets Qt6::Svg Qt6::Core5Compat Qt6::Network advapi32 user32
    scintilla_qt lexilla QWindowKit::Widgets
    kestrel_bridge)
qt_add_executable(kestrel WIN32 app/main.cpp app/SelfTest.cpp
    packaging/windows/kestrel.rc packaging/windows/kestrel.qrc)
target_link_libraries(kestrel PRIVATE kestrel_app shell32)
qt_add_executable(kestrel-recovery-probe tests/CrashRecoveryProcess.cpp)
target_link_libraries(kestrel-recovery-probe PRIVATE kestrel_app)
qt_add_executable(kestrel-single-instance-probe tests/SingleInstanceProcess.cpp)
target_link_libraries(kestrel-single-instance-probe PRIVATE kestrel_app)
qt_add_executable(kestrel-lsp-probe tests/LspProcess.cpp app/SelfTest.cpp)
target_link_libraries(kestrel-lsp-probe PRIVATE kestrel_app)
# 基准驱动只链接真实产品对象，不向产品各模块添加测量分支。
qt_add_executable(kestrel-bench-probe WIN32 tests/BenchProcess.cpp)
target_link_libraries(kestrel-bench-probe PRIVATE kestrel_app)
qt_add_executable(kestrel-qt-baseline WIN32 tests/QtBaseline.cpp)
target_link_libraries(kestrel-qt-baseline PRIVATE Qt6::Widgets)
# 大文件回归复用真实产品对象，不访问共享剪贴板。
qt_add_executable(kestrel-largefile-probe WIN32 tests/LargeFileProcess.cpp)
target_link_libraries(kestrel-largefile-probe PRIVATE kestrel_app)
# 启动/内存探针在 QApplication 前隔离配置；产品不承载采样专用参数。
qt_add_executable(kestrel-startup-probe WIN32 tests/StartupProcess.cpp)
target_link_libraries(kestrel-startup-probe PRIVATE kestrel_app)
