add_library(
	adhoc_relay
	STATIC
	include/adhoc_relay/protocol.h
	include/adhoc_relay/server.h
	include/adhoc_relay/sockets.h
	src/server.cpp
	src/sockets.cpp
)

target_include_directories(adhoc_relay PUBLIC include)
if(WIN32)
	target_link_libraries(adhoc_relay PUBLIC ws2_32)
else()
	find_package(Threads REQUIRED)
	target_link_libraries(adhoc_relay PUBLIC Threads::Threads)
endif()

# Standalone relay server for the players to run on a PC or a VPS
add_executable(vitalegacy-relay tools/relay_main.cpp)
target_link_libraries(vitalegacy-relay PRIVATE adhoc_relay)
