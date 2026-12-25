cmake_minimum_required(VERSION 3.23)
project(MiDisplayGallery LANGUAGES C CXX OBJC OBJCXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_OBJCXX_STANDARD 20)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(UIUI_BUILD_APPKIT OFF CACHE BOOL "" FORCE)
set(UIUI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(UIUI_FETCH_IPR OFF CACHE BOOL "" FORCE)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(UIUI_IPR_SOURCE_DIR "${UIUI}/External/IPR" CACHE PATH "" FORCE)
add_subdirectory("${UIUI}" UiUi EXCLUDE_FROM_ALL)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(PLATFORM "${UIUI_IPR_SOURCE_DIR}/Source/Platform")
set(METAL "${PLATFORM}/Metal")
file(GLOB_RECURSE BACKEND CONFIGURE_DEPENDS "${METAL}/*.mm")
list(REMOVE_ITEM BACKEND "${METAL}/ShaderResources.mm")
file(GLOB SHADERS CONFIGURE_DEPENDS "${METAL}/Shaders/*.metal" "${METAL}/Shaders/*.h")
set(GENERATED "${CMAKE_CURRENT_BINARY_DIR}/ShaderResources.mm")
add_custom_command(OUTPUT "${GENERATED}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/runtime_metal.py" "${METAL}" "${GENERATED}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/runtime_metal.py" "${METAL}/ShaderResources.mm" ${SHADERS}
    VERBATIM)
add_library(MiDisplayGallery SHARED Gallery.mm "${GENERATED}" ${BACKEND}
    "${METAL}/NSBundle+IPRModule.m"
)
target_include_directories(MiDisplayGallery PRIVATE "${UIUI}" "${PLATFORM}" "${UIUI}/Platform/AppKit/include")
target_compile_options(MiDisplayGallery PRIVATE -fobjc-arc -fvisibility=hidden)
target_link_libraries(MiDisplayGallery PRIVATE UiUi::UiUi "-framework Metal" "-framework QuartzCore"
    "-framework Foundation" "-framework CoreVideo" "-framework IOSurface" "-framework AppKit" "-framework CoreGraphics")
target_link_options(MiDisplayGallery PRIVATE -ObjC)

set_target_properties(MiDisplayGallery PROPERTIES INSTALL_NAME_DIR "@rpath" BUILD_WITH_INSTALL_NAME_DIR YES)
