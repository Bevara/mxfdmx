cmake_minimum_required(VERSION 3.7)
project(Filters)

include(filters.cmake)

add_definitions(-fpic)

SET(MXFDMX_SRC
        ${CMAKE_CURRENT_SOURCE_DIR}/dmx_mxf.c
        ${CMAKE_CURRENT_SOURCE_DIR}/dmx_package.c
        ${CMAKE_CURRENT_SOURCE_DIR}/mxf.c
        ${CMAKE_CURRENT_SOURCE_DIR}/package.c
        ${CMAKE_CURRENT_SOURCE_DIR}/raw_video.c
)

SET(MXFDMX_INC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

add_filter(mxfdmx
        "${MXFDMX_SRC}"
        ""
        []
        ""
        "${MXFDMX_INC}"
        ""
        "1")
