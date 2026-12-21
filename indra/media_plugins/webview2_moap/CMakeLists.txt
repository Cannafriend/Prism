if(WIN32)
    add_library(webview2_moap_poc STATIC
        webview2_moap_host.h
        webview2_moap_host.cpp
    )
    target_include_directories(webview2_moap_poc PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(webview2_moap_poc PRIVATE d3d11 opengl32)
endif()
