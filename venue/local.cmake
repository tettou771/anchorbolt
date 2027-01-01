# Project-specific CMake — loaded by trussc_app(); SURVIVES `trusscli update`
# (unlike CMakeLists.txt, which trusscli regenerates).
#
# The venue-side project: bin/anchorbolt (start, deploy, setup-autostart, kiosk,
# where). The fleet server is the sibling project ../server (anchorbolt-server).

# The binary is anchorbolt whatever this folder is called (trusscli names the
# target after the folder; it reads this name back for run / dist).
set(TC_OUTPUT_NAME anchorbolt)
set(TC_BUNDLE_ID com.trussc.anchorbolt)

# Shared sources (../common), the console subsystem and the E2E crypto.
include("${CMAKE_CURRENT_SOURCE_DIR}/../common/anchorbolt.cmake")
