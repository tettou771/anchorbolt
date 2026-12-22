# Project-specific CMake — loaded by trussc_app(); SURVIVES `trusscli update`
# (unlike CMakeLists.txt, which trusscli regenerates).
#
# The fleet server project: bin/anchorbolt-server (serve, token, approvals,
# where). The venue side is the sibling project ../venue (anchorbolt).

# The binary is anchorbolt-server whatever this folder is called (trusscli
# names the target after the folder; it reads this name back for run / dist).
set(TC_OUTPUT_NAME anchorbolt-server)
set(TC_BUNDLE_ID com.trussc.anchorbolt-server)

# Shared sources (../common), the console subsystem and the E2E crypto.
include("${CMAKE_CURRENT_SOURCE_DIR}/../common/anchorbolt.cmake")

# The dashboard (dashboard/: index.html, its CSS and JS, the webhook guide) is
# served from the binary, which needs no files beside it: embed-dashboard.cmake
# writes these files into DashboardFiles.cpp in the build directory, again
# whenever one of them changes.
set(AB_DASHBOARD_FILES index.html dashboard.css dashboard.js notify-help.html notify-help.css)
# Served only with serve --e2e-preview (a preview: the E2E core and its
# known-answer test in a dedicated Worker; docs/ARCHITECTURE.md). The test
# code and two of the vector files are the ones scripts/dev/e2e-smoke.sh
# runs, embedded from where they are. Order matters: a .js file names only
# files before it ({{asset:...}}).
set(AB_E2E_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../scripts/dev/e2e")
set(AB_DASHBOARD_PREVIEW_FILES noble-pqc.js e2e.js "${AB_E2E_DIR}/tests.js"
    "${AB_E2E_DIR}/e2e-vectors.json" "${AB_E2E_DIR}/hpke-pq-vectors.json" e2e-worker.js e2e-preview.js)
set(AB_DASHBOARD_PREVIEW_NAMES)
foreach(f IN LISTS AB_DASHBOARD_PREVIEW_FILES)
    get_filename_component(n "${f}" NAME)
    list(APPEND AB_DASHBOARD_PREVIEW_NAMES "${n}")
endforeach()
list(JOIN AB_DASHBOARD_PREVIEW_NAMES "," AB_DASHBOARD_PREVIEW_ARG)
list(APPEND AB_DASHBOARD_FILES ${AB_DASHBOARD_PREVIEW_FILES})
set(AB_DASHBOARD_CPP "${CMAKE_CURRENT_BINARY_DIR}/generated/DashboardFiles.cpp")
set(AB_DASHBOARD_DEPENDS)
foreach(f IN LISTS AB_DASHBOARD_FILES)
    if(IS_ABSOLUTE "${f}")
        list(APPEND AB_DASHBOARD_DEPENDS "${f}")
    else()
        list(APPEND AB_DASHBOARD_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/dashboard/${f}")
    endif()
endforeach()
add_custom_command(
    OUTPUT "${AB_DASHBOARD_CPP}"
    COMMAND "${CMAKE_COMMAND}" "-DIN=${CMAKE_CURRENT_SOURCE_DIR}/dashboard" "-DOUT=${AB_DASHBOARD_CPP}"
            "-DPREVIEW=${AB_DASHBOARD_PREVIEW_ARG}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/embed-dashboard.cmake" ${AB_DASHBOARD_FILES}
    DEPENDS ${AB_DASHBOARD_DEPENDS} "${CMAKE_CURRENT_SOURCE_DIR}/embed-dashboard.cmake"
    COMMENT "Embedding the dashboard (server/dashboard/)"
    VERBATIM)
target_sources(${PROJECT_NAME} PRIVATE "${AB_DASHBOARD_CPP}")
