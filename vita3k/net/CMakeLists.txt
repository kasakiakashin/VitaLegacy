add_library(
    net
    STATIC
    include/net/adhoc_tunnel.h
    include/net/epoll.h
    include/net/functions.h
    include/net/state.h
    include/net/types.h
    include/net/socket.h
    src/adhoc_tunnel.cpp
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
