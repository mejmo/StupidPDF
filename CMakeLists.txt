cmake_minimum_required(VERSION 3.20)
project(StupidPDF CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")  # no VC++ runtime to install
set(PDFIUM ${CMAKE_SOURCE_DIR}/third_party/pdfium)

add_executable(StupidPDF WIN32 src/main.cpp src/engine.cpp src/links.cpp src/ocr.cpp src/print.cpp src/settings.cpp src/theme.cpp src/app.rc)
target_include_directories(StupidPDF PRIVATE ${PDFIUM}/include)
target_compile_definitions(StupidPDF PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
target_compile_options(StupidPDF PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/W4 /utf-8 /permissive- /guard:cf>)
target_link_libraries(StupidPDF PRIVATE ${PDFIUM}/lib/pdfium.dll.lib user32 gdi32 msimg32 shell32 comdlg32 winspool normaliz advapi32 comctl32 uxtheme dwmapi windowsapp delayimp)
# Loaded on first use, so they don't slow down startup.
target_link_options(StupidPDF PRIVATE /MANIFEST:NO /GUARD:CF /CETCOMPAT /STACK:8388608
    /DELAYLOAD:pdfium.dll /DELAYLOAD:comdlg32.dll /DELAYLOAD:msimg32.dll /DELAYLOAD:winspool.drv /DELAYLOAD:comctl32.dll /DELAYLOAD:uxtheme.dll /DELAYLOAD:dwmapi.dll)
set_property(TARGET StupidPDF PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
add_custom_command(TARGET StupidPDF POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${PDFIUM}/bin/pdfium.dll $<TARGET_FILE_DIR:StupidPDF>)

# In a folder of its own, as everything next to the program gets signed.
add_executable(unit_test tests/unit_test.cpp src/links.cpp)
target_compile_definitions(unit_test PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
target_compile_options(unit_test PRIVATE /W4 /utf-8 /permissive-)
target_link_libraries(unit_test PRIVATE shell32 normaliz)
set_target_properties(unit_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/unittest)
