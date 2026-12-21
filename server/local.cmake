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
