add_library(
	cloud_sync
	STATIC
	include/cloud_sync/google_drive.h
	src/auth.cpp
	src/common.cpp
	src/common.h
	src/drive_config.h
	src/sync.cpp
)

target_include_directories(cloud_sync PUBLIC include)
target_link_libraries(cloud_sync PRIVATE adhoc_relay util libcurl crypto yaml-cpp)

# Helper checks: cmake --build . --target cloud-sync-test
add_executable(cloud-sync-test EXCLUDE_FROM_ALL tests/cloud_test.cpp src/common.cpp)
target_link_libraries(cloud-sync-test PRIVATE libcurl crypto yaml-cpp)
