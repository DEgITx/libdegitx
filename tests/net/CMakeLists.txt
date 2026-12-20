degitx_add_test(net
    SOURCES
        address_test.cpp
        any_stream_test.cpp
        buffer_test.cpp
        callback_test.cpp
        connect_test.cpp
        interface_monitor_test.cpp
        ip_address_test.cpp
        tcp_test.cpp
        udp_batch_test.cpp
        udp_test.cpp
        ../async/sockets.cpp
)
if(DEGITX_SYSTEM STREQUAL "windows")
    target_link_libraries(degitx_test_net PRIVATE ws2_32)
endif()
