cmake_minimum_required(VERSION 3.16)
project(desktop_receiver CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(APPLE)
  enable_language(OBJCXX)
  add_executable(receiver src/main.cpp src/uvc_mac.mm)
  set_source_files_properties(src/uvc_mac.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
  target_compile_options(receiver PRIVATE -Wall -Wno-deprecated-declarations)
  target_link_libraries(receiver
    "-framework AVFoundation"
    "-framework CoreMedia"
    "-framework CoreVideo"
    "-framework Foundation")
elseif(WIN32)
  add_executable(receiver src/main.cpp src/uvc_win.cpp)
  target_compile_definitions(receiver PRIVATE UNICODE _UNICODE)
  target_compile_options(receiver PRIVATE /W3)
  target_link_libraries(receiver mfplat mfreadwrite mfuuid ole32)
else()
  message(FATAL_ERROR "only macOS and Windows are implemented")
endif()
