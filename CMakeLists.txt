cmake_minimum_required(VERSION 3.20)
project(StupidPDF CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")  # no VC++ runtime to install
set(PDFIUM ${CMAKE_SOURCE_DIR}/third_party/pdfium)

add_executable(StupidPDF WIN32 src/main.cpp src/engine.cpp src/links.cpp src/ocr.cpp src/pdf.cpp src/print.cpp src/protocol.cpp src/sandbox.cpp src/settings.cpp src/theme.cpp src/toolbar.cpp src/update.cpp src/app.rc)
target_include_directories(StupidPDF PRIVATE ${PDFIUM}/include)
target_compile_definitions(StupidPDF PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
target_compile_options(StupidPDF PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/W4 /utf-8 /permissive- /guard:cf>)
target_link_libraries(StupidPDF PRIVATE ${PDFIUM}/lib/pdfium.dll.lib user32 gdi32 msimg32 shell32 comdlg32 winspool normaliz userenv advapi32 comctl32 uxtheme dwmapi winhttp windowsapp delayimp)
# Loaded on first use, so they don't slow down startup.
target_link_options(StupidPDF PRIVATE /MANIFEST:NO /GUARD:CF /CETCOMPAT /STACK:8388608
    /DELAYLOAD:pdfium.dll /DELAYLOAD:comdlg32.dll /DELAYLOAD:msimg32.dll /DELAYLOAD:winspool.drv /DELAYLOAD:comctl32.dll /DELAYLOAD:uxtheme.dll /DELAYLOAD:dwmapi.dll /DELAYLOAD:winhttp.dll /DELAYLOAD:userenv.dll
    /DELAYLOAD:shell32.dll /DELAYLOAD:normaliz.dll /DELAYLOAD:oleaut32.dll /DELAYLOAD:api-ms-win-core-com-l1-1-0.dll
    /DELAYLOAD:api-ms-win-core-winrt-l1-1-0.dll /DELAYLOAD:api-ms-win-core-winrt-error-l1-1-1.dll)
set_property(TARGET StupidPDF PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
add_custom_command(TARGET StupidPDF POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${PDFIUM}/bin/pdfium.dll $<TARGET_FILE_DIR:StupidPDF>)

option(ASAN "Build the tests with AddressSanitizer" OFF)
# In a folder of its own, as everything next to the program gets signed.
set(SANDBOXED src/links.cpp src/ocr.cpp src/pdf.cpp src/protocol.cpp src/sandbox.cpp)
add_executable(unit_test tests/unit_test.cpp src/update.cpp ${SANDBOXED})
target_include_directories(unit_test PRIVATE ${PDFIUM}/include)
target_compile_definitions(unit_test PRIVATE SANDBOX_TEST_HOOKS $<$<BOOL:${ASAN}>:SANDBOX_UNCONFINED> UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
target_compile_options(unit_test PRIVATE /W4 /utf-8 /permissive- /Zi $<$<BOOL:${ASAN}>:/fsanitize=address>)
target_link_libraries(unit_test PRIVATE ${PDFIUM}/lib/pdfium.dll.lib user32 gdi32 shell32 normaliz userenv advapi32 ws2_32 winhttp windowsapp delayimp)
target_link_options(unit_test PRIVATE /DEBUG /INCREMENTAL:NO /DELAYLOAD:pdfium.dll /DELAYLOAD:ws2_32.dll)
add_custom_command(TARGET unit_test POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${PDFIUM}/bin/pdfium.dll $<TARGET_FILE_DIR:unit_test>)
set_target_properties(unit_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/unittest)

# Only built when asked for: cmake -B build/asan -DASAN=ON ..., then --target fuzz. See tests/fuzz.py.
add_executable(fuzz EXCLUDE_FROM_ALL tests/fuzz.cpp src/engine.cpp src/print.cpp ${SANDBOXED})
target_include_directories(fuzz PRIVATE ${PDFIUM}/include)
target_compile_definitions(fuzz PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00 $<$<BOOL:${ASAN}>:SANDBOX_UNCONFINED>)
target_compile_options(fuzz PRIVATE /W4 /utf-8 /permissive- /Zi $<$<BOOL:${ASAN}>:/fsanitize=address>)
target_link_libraries(fuzz PRIVATE ${PDFIUM}/lib/pdfium.dll.lib user32 gdi32 shell32 comdlg32 winspool normaliz userenv advapi32 windowsapp delayimp)
target_link_options(fuzz PRIVATE /DEBUG /INCREMENTAL:NO /STACK:8388608 /DELAYLOAD:pdfium.dll)
set_target_properties(fuzz PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/fuzz)
add_custom_command(TARGET fuzz POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${PDFIUM}/bin/pdfium.dll $<TARGET_FILE_DIR:fuzz>)

# Newer compilers put AddressSanitizer in a DLL that is only found in their own command prompt.
if(ASAN)
    get_filename_component(TOOLS ${CMAKE_CXX_COMPILER} DIRECTORY)
    if(EXISTS ${TOOLS}/clang_rt.asan_dynamic-x86_64.dll)
        foreach(test unit_test fuzz)
            add_custom_command(TARGET ${test} POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different ${TOOLS}/clang_rt.asan_dynamic-x86_64.dll $<TARGET_FILE_DIR:${test}>)
        endforeach()
    endif()
endif()
