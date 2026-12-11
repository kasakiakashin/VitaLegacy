add_library(
    net
    STATIC
    include/net/adhoc_tunnel.h
    include/net/adhoc_iroh.h
    include/net/epoll.h
    include/net/functions.h
    include/net/state.h
    include/net/types.h
    include/net/socket.h
    src/adhoc_tunnel.cpp
    src/adhoc_iroh.cpp
    src/net.cpp
    src/epoll.cpp
    src/posixsocket.cpp
    src/p2psocket.cpp
)

target_include_directories(net PUBLIC include)
target_link_libraries(net PUBLIC emuenv mem np adhoc_relay)
target_link_libraries(net PRIVATE util)
if (WIN32)
    target_link_libraries(net PRIVATE winsock)
endif()
if (USE_IROH_P2P)
    target_link_libraries(net PRIVATE iroh_vita3k_ffi)
    target_compile_definitions(net PRIVATE USE_IROH_P2P)
endif()

# End-to-end test of the ad-hoc tunnel (two processes and a relay), built on demand
add_executable(adhoc-tunnel-test EXCLUDE_FROM_ALL tests/tunnel_test.cpp src/adhoc_tunnel.cpp)
target_include_directories(adhoc-tunnel-test PRIVATE include)
target_link_libraries(adhoc-tunnel-test PRIVATE adhoc_relay util)
