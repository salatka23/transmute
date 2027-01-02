# Owner: r4 / runtime. fx host seams (src/fx/host/README.md, docs/FX_HOST_SEAMS.md).
#
# TRANSMUTE_FX_HOST picks the backend at compile time: src/fx/host/<backend>/
# provides the definitions and TRANSMUTE_FX_HOST_<BACKEND>=1 selects its
# inline headers: win32 or linux.
if(WIN32)
    set(fx_host_default win32)
else()
    set(fx_host_default linux)
endif()
set(TRANSMUTE_FX_HOST "${fx_host_default}" CACHE STRING "fx engine host backend (win32, linux)")
set_property(CACHE TRANSMUTE_FX_HOST PROPERTY STRINGS win32 linux)
if(NOT IS_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}/${TRANSMUTE_FX_HOST}")
    message(FATAL_ERROR "TRANSMUTE_FX_HOST=${TRANSMUTE_FX_HOST}: no backend src/fx/host/${TRANSMUTE_FX_HOST}/")
endif()
file(GLOB fx_host_sources CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/${TRANSMUTE_FX_HOST}/*.cpp")
fx_add_library(fx_host ${fx_host_sources})
string(TOUPPER "${TRANSMUTE_FX_HOST}" fx_host_upper)
target_compile_definitions(fx_host PUBLIC TRANSMUTE_FX_HOST_${fx_host_upper}=1)

fx_add_test(fx_host_tests
    SOURCES
        ${CMAKE_CURRENT_LIST_DIR}/tests/host_tests.cpp
        ${CMAKE_CURRENT_LIST_DIR}/tests/host_${TRANSMUTE_FX_HOST}_tests.cpp
    LIBS fx_host
)
if(WIN32 AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND NOT MSVC)
    # host_sample_thread resolves a local function by name, also in Release.
    target_compile_options(fx_host_tests PRIVATE -g -gcodeview)
    target_link_options(fx_host_tests PRIVATE LINKER:/DEBUG)
endif()
