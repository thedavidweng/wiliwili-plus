cmake_minimum_required(VERSION 3.20)

# Project Info
project(wiliwili-uwp)

option(UWP_STORE_UPLOAD "Configure UWP build for unsigned Microsoft Store upload (.msixupload with PDB symbols)" OFF)
set(UWP_MANIFEST_PATH "" CACHE FILEPATH "Override path to Package.appxmanifest")
set(UWP_VERSION_MAJOR "1" CACHE STRING "UWP app major version")
set(UWP_VERSION_MINOR "6" CACHE STRING "UWP app minor version")
set(UWP_VERSION_REVISION "2" CACHE STRING "UWP app revision version")

set(VERSION_MAJOR "${UWP_VERSION_MAJOR}")
set(VERSION_MINOR "${UWP_VERSION_MINOR}")
set(VERSION_REVISION "${UWP_VERSION_REVISION}")
set(VERSION_BUILD "99")
set(PROJECT_AUTHOR "xfangfang")
set(PACKAGE_NAME cn.xfangfang.wiliwili)
set(APP_VERSION "${VERSION_MAJOR}.${VERSION_MINOR}.${VERSION_REVISION}")
set(GIT_TAG_VERSION "${VERSION_MAJOR}.${VERSION_MINOR}.${VERSION_REVISION}-uwp")
set(GIT_TAG_SHORT "uwp")

set(WILIWILI_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../..")

set(DISABLE_OPENCC ON)
set(VERIFY_SSL OFF)

# version
list(APPEND APP_PLATFORM_OPTION
   -DBUILD_PACKAGE_NAME=${PACKAGE_NAME}
   -DBUILD_VERSION_MAJOR=${VERSION_MAJOR}
   -DBUILD_VERSION_MINOR=${VERSION_MINOR}
   -DBUILD_VERSION_REVISION=${VERSION_REVISION}
)

#git_info(GIT_TAG_VERSION GIT_TAG_SHORT)
list(APPEND APP_PLATFORM_OPTION -DBUILD_TAG_VERSION=${GIT_TAG_VERSION} -DBUILD_TAG_SHORT=${GIT_TAG_SHORT})

# uwp res
if (UWP_MANIFEST_PATH)
    set(UWP_EFFECTIVE_MANIFEST "${UWP_MANIFEST_PATH}")
else ()
    set(UWP_EFFECTIVE_MANIFEST "${CMAKE_CURRENT_SOURCE_DIR}/wiliwili-uwp/Package.appxmanifest")
endif ()
set(TEMPLATE_FILES
    ${UWP_EFFECTIVE_MANIFEST}
)
if (NOT UWP_STORE_UPLOAD)
    list(APPEND TEMPLATE_FILES
        ${CMAKE_CURRENT_SOURCE_DIR}/wiliwili-uwp/Windows_TemporaryKey.pfx
    )
endif ()

file(GLOB_RECURSE PACKAGE_ASSETS_FILES "${CMAKE_CURRENT_SOURCE_DIR}/wiliwili-uwp/Assets/*")
set_property(SOURCE ${PACKAGE_ASSETS_FILES} PROPERTY VS_DEPLOYMENT_CONTENT 1)
set_property(SOURCE ${PACKAGE_ASSETS_FILES} PROPERTY VS_DEPLOYMENT_LOCATION "Assets")

# resource
set(PROJECT_RESOURCES "${WILIWILI_ROOT}/resources")

function(add_deployment_content BASE_PATH FILE)
    set_property(SOURCE ${FILE} PROPERTY VS_TOOL_OVERRIDE None)
    set_property(SOURCE ${FILE} PROPERTY VS_DEPLOYMENT_CONTENT 1)
    get_filename_component(FILE_DIR ${FILE} DIRECTORY ABSOLUTE)
    file(RELATIVE_PATH TARGET_PATH ${BASE_PATH} ${FILE_DIR})
    set_property(SOURCE ${FILE} PROPERTY VS_DEPLOYMENT_LOCATION ${TARGET_PATH})
endfunction(add_deployment_content)

file(GLOB_RECURSE PROJECT_RESOURCES_FILES "${PROJECT_RESOURCES}/*")

foreach(FILE IN LISTS PROJECT_RESOURCES_FILES)
    add_deployment_content("${PROJECT_RESOURCES}/.." "${FILE}")
endforeach()
source_group(TREE "${PROJECT_RESOURCES}" PREFIX "resource" FILES ${PROJECT_RESOURCES_FILES})

# source 
set(HEADER_INCLUDES)

file(GLOB_RECURSE MAIN_SRC "${WILIWILI_ROOT}/wiliwili/source/*.cpp")
list(APPEND HEADER_INCLUDES ${WILIWILI_ROOT}/wiliwili/include)
list(APPEND HEADER_INCLUDES ${WILIWILI_ROOT}/wiliwili/include/api)

file(GLOB_RECURSE PDR_SRC ${WILIWILI_ROOT}/library/libpdr/src/*.cpp)
list(APPEND HEADER_INCLUDES ${WILIWILI_ROOT}/library/libpdr/include)

file(GLOB_RECURSE PYSTRING_SRC ${WILIWILI_ROOT}/library/pystring/*.cpp)
list(APPEND HEADER_INCLUDES ${WILIWILI_ROOT}/library/pystring)

source_group(TREE "${WILIWILI_ROOT}" PREFIX "sources" FILES ${MAIN_SRC} ${PDR_SRC} ${PYSTRING_SRC})


file(GLOB_RECURSE PROJECT_RESOURCES2 "${CMAKE_CURRENT_SOURCE_DIR}/libs/mpv/bin/*.dll")
set_property(SOURCE ${PROJECT_RESOURCES2} PROPERTY VS_DEPLOYMENT_CONTENT 1)
set_property(SOURCE ${PROJECT_RESOURCES2} PROPERTY VS_DEPLOYMENT_LOCATION ".")

# Target
add_executable(${PROJECT_NAME} WIN32 ${MAIN_SRC} ${PDR_SRC} ${PROJECT_RESOURCES2} ${PYSTRING_SRC} ${TEMPLATE_FILES} ${PROJECT_RESOURCES_FILES} ${PACKAGE_ASSETS_FILES})


list(APPEND HEADER_INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/libs/mpv/include)
target_link_libraries(${PROJECT_NAME} ${CMAKE_CURRENT_SOURCE_DIR}/libs/mpv/lib/mpv.lib)

find_package(lunasvg CONFIG REQUIRED)
target_link_libraries(${PROJECT_NAME} lunasvg::lunasvg)

add_subdirectory(${WILIWILI_ROOT}/library/mongoose ${CMAKE_CURRENT_BINARY_DIR}/mongoose EXCLUDE_FROM_ALL)
target_link_libraries(${PROJECT_NAME} mongoose)

find_package(unofficial-nayuki-qr-code-generator CONFIG REQUIRED)
target_link_libraries(${PROJECT_NAME} unofficial::nayuki-qr-code-generator::nayuki-qr-code-generator)

find_package(OpenSSL REQUIRED)
target_link_libraries(${PROJECT_NAME} OpenSSL::SSL OpenSSL::Crypto)

find_package(CURL REQUIRED)
target_link_libraries(${PROJECT_NAME} CURL::libcurl)

find_package(ZLIB REQUIRED)
target_link_libraries(${PROJECT_NAME}  ZLIB::ZLIB)

find_package(cpr CONFIG REQUIRED)
target_link_libraries(${PROJECT_NAME} cpr::cpr)

target_link_libraries(${PROJECT_NAME} borealis)

target_include_directories(${PROJECT_NAME} PUBLIC  ${HEADER_INCLUDES} )
target_compile_options(${PROJECT_NAME} PRIVATE -DBRLS_RESOURCES_DIR="." ${APP_PLATFORM_OPTION})
target_compile_definitions(${PROJECT_NAME} PRIVATE NO_GA BOREALIS_USE_STD_THREAD __WINRT__ __WINRT_NEW__ BOREALIS_USE_D3D11  NOMINMAX _SILENCE_ALL_CXX17_DEPRECATION_WARNINGS _WINSOCK_DEPRECATED_NO_WARNINGS _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_WARNINGS)
if (UWP_STORE_UPLOAD)
    target_compile_options(${PROJECT_NAME} PRIVATE $<$<CONFIG:Release>:/Zi>)
    target_link_options(${PROJECT_NAME} PRIVATE $<$<CONFIG:Release>:/DEBUG /OPT:REF /OPT:ICF>)
endif ()
