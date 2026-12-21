if(WIN32)
    set(WEBVIEW2_SDK_ROOT "${CMAKE_SOURCE_DIR}/../tools/webview2/build/native")
    if(EXISTS "${WEBVIEW2_SDK_ROOT}/include/WebView2.h" AND EXISTS "${WEBVIEW2_SDK_ROOT}/x64/WebView2LoaderStatic.lib")
        add_library(webview2_moap_poc STATIC
            webview2_moap_host.h
            webview2_moap_host.cpp
        )
        target_include_directories(webview2_moap_poc PUBLIC
            ${CMAKE_CURRENT_SOURCE_DIR}
            ${WEBVIEW2_SDK_ROOT}/include
        )
        target_link_libraries(webview2_moap_poc PRIVATE
            d3d11
            opengl32
            "${WEBVIEW2_SDK_ROOT}/x64/WebView2LoaderStatic.lib"
        )
    else()
        message(STATUS "WebView2 SDK not found at ${WEBVIEW2_SDK_ROOT}; skipping webview2_moap_poc")
    endif()
endif()
