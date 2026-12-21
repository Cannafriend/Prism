if(WIN32)
    set(WEBVIEW2_SDK_ROOT "${CMAKE_SOURCE_DIR}/../tools/webview2/build/native")
    if(NOT EXISTS "${WEBVIEW2_SDK_ROOT}/include/WebView2.h")
        file(GLOB WEBVIEW2_NUGET_DIRS "$ENV{USERPROFILE}/.nuget/packages/microsoft.web.webview2/*/build/native")
        if(WEBVIEW2_NUGET_DIRS)
            list(SORT WEBVIEW2_NUGET_DIRS)
            list(GET WEBVIEW2_NUGET_DIRS -1 WEBVIEW2_SDK_ROOT)
        endif()
    endif()

    if(EXISTS "${WEBVIEW2_SDK_ROOT}/include/WebView2.h" AND EXISTS "${WEBVIEW2_SDK_ROOT}/x64/WebView2LoaderStatic.lib")
        message(STATUS "Found WebView2 SDK at ${WEBVIEW2_SDK_ROOT}; enabling webview2_moap_poc")
        add_library(webview2_moap_poc STATIC
            webview2_moap_host.h
            webview2_moap_host.cpp
        )
        target_compile_features(webview2_moap_poc PRIVATE cxx_std_20)
        target_compile_options(webview2_moap_poc PRIVATE /EHsc /bigobj)
        target_compile_definitions(webview2_moap_poc PUBLIC PRISM_HAS_WEBVIEW2_MOAP=1)
        target_include_directories(webview2_moap_poc PUBLIC
            ${CMAKE_CURRENT_SOURCE_DIR}
        )
        target_include_directories(webview2_moap_poc SYSTEM PRIVATE
            "${WEBVIEW2_SDK_ROOT}/include"
        )
        target_link_libraries(webview2_moap_poc PUBLIC
            d3d11
            dxgi
            opengl32
            coremessaging
            windowsapp
            "${WEBVIEW2_SDK_ROOT}/x64/WebView2LoaderStatic.lib"
        )
    else()
        message(STATUS "WebView2 SDK not found at ${WEBVIEW2_SDK_ROOT}; building stub webview2_moap_poc")
        add_library(webview2_moap_poc INTERFACE)
    endif()
endif()
