cmake_minimum_required(VERSION 3.20)
project(VideoAnalysis)

option(BUILD_TESTS "build test" OFF)

set(MODEL_DEPLOY_PATH "E:/CLionProjects/ModelDeploy/build/install" CACHE PATH "ModelDeploy path")
set(MODELDEPLOY_INCLUDE_DIR "${MODEL_DEPLOY_PATH}/include")
set(MODELDEPLOY_LIBRARY_DIR "${MODEL_DEPLOY_PATH}/lib")
# macos /usr/local/Cellar/ffmpeg/6.1.1_2
set(FFMPEG_PATH "E:/develop/ffmpeg" CACHE PATH "ffmpeg path")
set(FFMPEG_INCLUDE_DIRS "${FFMPEG_PATH}/include")
set(FFMPEG_LIBRARY_DIRS "${FFMPEG_PATH}/lib")
if (WIN32)
    if (MSVC)
        add_compile_options("$<$<C_COMPILER_ID:MSVC>:/utf-8>")
        add_compile_options("$<$<CXX_COMPILER_ID:MSVC>:/utf-8>")
    endif ()
endif ()

include_directories(${CMAKE_SOURCE_DIR})


set(CMAKE_CXX_STANDARD 17)
# 添加FastDeploy依赖头文件
set(FFMPEG_LIBRARIES
        avdevice
        avfilter
        avformat
        avcodec
        swresample
        swscale
        avutil
)

set(SOURCE_DIR "${CMAKE_SOURCE_DIR}/src")

file(GLOB CPPSOURCES ${SOURCE_DIR}/*.h ${SOURCE_DIR}/*.cpp)
list(APPEND SOURCES ${CPPSOURCES})

add_definitions(-DVP)
add_library(VideoPush SHARED ${SOURCES})
target_include_directories(VideoPush PUBLIC ${FFMPEG_INCLUDE_DIRS} ${MODELDEPLOY_INCLUDE_DIR})
target_link_directories(VideoPush PUBLIC ${FFMPEG_LIBRARY_DIRS} ${MODELDEPLOY_LIBRARY_DIR})
target_link_libraries(VideoPush ${FFMPEG_LIBRARIES} ModelDeploySDK)

add_executable(${PROJECT_NAME} main.cpp)
target_link_libraries(${PROJECT_NAME} VideoPush)

if (BUILD_TESTS)
    #    add_subdirectory(third_party/googletest)
    add_subdirectory(test)
    #    # 添加Google Test
endif ()