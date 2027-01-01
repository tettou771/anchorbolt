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

# The dashboard (dashboard/: index.html, CSS, JS, icon and webhook guide) is
# served from the binary, which needs no files beside it: embed-dashboard.cmake
# writes these files into DashboardFiles.cpp in the build directory, again
# whenever one of them changes. e2e.js and noble-pqc.js are not served yet.
set(AB_DASHBOARD_FILES index.html dashboard.css dashboard.js favicon.svg apple-touch-icon.png notify-help.html notify-help.css)
set(AB_DASHBOARD_CPP "${CMAKE_CURRENT_BINARY_DIR}/generated/DashboardFiles.cpp")
list(TRANSFORM AB_DASHBOARD_FILES PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/dashboard/"
     OUTPUT_VARIABLE AB_DASHBOARD_DEPENDS)
add_custom_command(
    OUTPUT "${AB_DASHBOARD_CPP}"
    COMMAND "${CMAKE_COMMAND}" "-DIN=${CMAKE_CURRENT_SOURCE_DIR}/dashboard" "-DOUT=${AB_DASHBOARD_CPP}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/embed-dashboard.cmake" ${AB_DASHBOARD_FILES}
    DEPENDS ${AB_DASHBOARD_DEPENDS} "${CMAKE_CURRENT_SOURCE_DIR}/embed-dashboard.cmake"
    COMMENT "Embedding the dashboard (server/dashboard/)"
    VERBATIM)
target_sources(${PROJECT_NAME} PRIVATE "${AB_DASHBOARD_CPP}")
