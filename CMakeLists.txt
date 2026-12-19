cmake_minimum_required(VERSION 3.23)

if(NOT AsyncFw_PROJECT_NAME)
  set(AsyncFw_PROJECT_NAME AsyncFw)
endif()

include(cmake/version.cmake)

#defines.cmake
#set(BUILD_SHARED_LIBS ON)
#set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)

### __tsan_on_report -> break point function for debugger

#set(COMPILER_FLAGS "-g -fsanitize=thread")
#set(COMPILER_FLAGS "-g -fsanitize=address,undefined")
#set(CMAKE_C_FLAGS "${COMPILER_FLAGS}")
#set(CMAKE_CXX_FLAGS "${COMPILER_FLAGS}")
#set(CMAKE_C_COMPILER clang)
#set(CMAKE_CXX_COMPILER clang++)

#set(ENABLE_IO_URING ON)

#add_definitions(-DEPOLL_EDGE_TRIGGERED)
#add_definitions(-DIO_URING_ASYNC_CANCEL)
#add_definitions(-DUSE_SSL_BIO_PAIR)

#add_definitions(-DLS_NO_TRACE)
#add_definitions(-DLS_NO_DEBUG)
#add_definitions(-DLS_NO_INFO)
#add_definitions(-DLS_NO_NOTICE)
#add_definitions(-DLS_NO_WARNING)
#add_definitions(-DLS_NO_ERROR)

#add_definitions(-DCHECK_EXECUTION_THREAD)

#add_definitions(-DEXTEND_LOGSTREAM_TRACE)
#add_definitions(-DEXTEND_RRD_TRACE)
#add_definitions(-DEXTEND_THREAD_TRACE)
#add_definitions(-DEXTEND_SOCKET_TRACE)
#add_definitions(-DEXTEND_FILESYSTEMWATCHER_TRACE)
#add_definitions(-DEXTEND_SYSTEMPROCESS_TRACE)
#add_definitions(-DEXTEND_LOG_TRACE)
#add_definitions(-DEXTEND_FUNCTIONCONNECTOR_TRACE)
#add_definitions(-DEXTEND_HTTP_TRACE)
#add_definitions(-DEXTEND_MDNS_TRACE)
#add_definitions(-DEXTEND_TLSCONTEXT_TRACE)
#-- defines.cmake

if(NOT FINAL_RELEASE AND EXISTS "${CMAKE_CURRENT_LIST_DIR}/defines.cmake")
  include("${CMAKE_CURRENT_LIST_DIR}/defines.cmake")
endif()

project(${AsyncFw_PROJECT_NAME} VERSION ${VERSION_STRING} LANGUAGES C CXX)

message(STATUS "CMAKE_SYSTEM_PROCESSOR: ${CMAKE_SYSTEM_PROCESSOR}")

if(WIN32)
#need for run examples in wine : "export SSL_CERT_FILE=/etc/ssl/certs/ca-certificates.crt"
  if(NOT WIN32_INCLUDE_DIR OR NOT WIN32_LIB_DIR)
    message(FATAL_ERROR "WIN32_INCLUDE_DIR OR WIN32_LIB_DIR not set")
  endif()
  set(CMAKE_WINDOWS_EXPORT_ALL_SYMBOLS ON)
  include_directories(${WIN32_INCLUDE_DIR})
  link_directories(${WIN32_LIB_DIR})
  if(WIN32_USE_CARES)
    message(STATUS "WIN32_USE_CARES")
    find_package(c-ares CONFIG)
  endif()
endif()

if(NOT MSVC)
  add_compile_options(-Wall -Wno-psabi)
else()
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN strcasecmp=_stricmp strncasecmp=_strnicmp)
  add_compile_options(/W4 /utf-8 /EHsc /wd4267 /wd4244 /wd4458)
endif()

if(USE_QAPPLICATION)
  message(STATUS "USE_QAPPLICATION")
  find_package(Qt6 CONFIG COMPONENTS Core)
endif()

file(GLOB AsyncFw_INCLUDE include/AsyncFw/*)

add_custom_target(additional-files SOURCES AsyncFwConfig.cmake README.md example.dox example/snippet.dox ${AsyncFw_INCLUDE})

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(AsyncFw_INTERNAL_HEADERS
  "${CMAKE_CURRENT_LIST_DIR}/core/init_priority.hpp"
  "${CMAKE_CURRENT_LIST_DIR}/core/extend_trace.hpp"
  "${CMAKE_CURRENT_LIST_DIR}/core/console_msg.hpp"
  "${CMAKE_CURRENT_LIST_DIR}/core/endian.hpp"
)

set(AsyncFw_CORE_HEADERS
  "${CMAKE_CURRENT_LIST_DIR}/core/AbstractThread.h"
  "${CMAKE_CURRENT_LIST_DIR}/core/Thread.h"
  "${CMAKE_CURRENT_LIST_DIR}/core/AnyData.h"
  "${CMAKE_CURRENT_LIST_DIR}/core/LockData.h"
  "${CMAKE_CURRENT_LIST_DIR}/core/AbstractSocket.h"
  "${CMAKE_CURRENT_LIST_DIR}/core/AbstractTlsSocket.h"
  "${CMAKE_CURRENT_LIST_DIR}/core/TlsContext.h"
  "${CMAKE_CURRENT_LIST_DIR}/core/FunctionConnector.h"
  "${CMAKE_CURRENT_LIST_DIR}/core/LogStream.h"
  "${CMAKE_CURRENT_LIST_DIR}/core/DataArray.h"
  "${CMAKE_CURRENT_LIST_DIR}/core/invocable.hpp"
)

set(AsyncFw_CORE_SOURCES
  "core/AbstractThread.cpp"
  "core/Thread.cpp"
  "core/AbstractSocket.cpp"
  "core/AbstractTlsSocket.cpp"
  "core/DataArray.cpp"
  "core/LogStream.cpp"
  "core/TlsContext.cpp"
  "core/FunctionConnector.cpp"
  "core/AnyData.cpp"
  "core/console_msg.cpp"
)

set(AsyncFw_MAIN_HEADERS
  "${CMAKE_CURRENT_LIST_DIR}/main/ListenSocket.h"
  "${CMAKE_CURRENT_LIST_DIR}/main/Cache.h"
  "${CMAKE_CURRENT_LIST_DIR}/main/Coroutine.h"
  "${CMAKE_CURRENT_LIST_DIR}/main/Timer.h"
  "${CMAKE_CURRENT_LIST_DIR}/main/PollNotifier.h"
  "${CMAKE_CURRENT_LIST_DIR}/main/ThreadPool.h"
  "${CMAKE_CURRENT_LIST_DIR}/main/File.h"
  "${CMAKE_CURRENT_LIST_DIR}/main/Cryptor.h"
  "${CMAKE_CURRENT_LIST_DIR}/main/MainThread.h"
  "${CMAKE_CURRENT_LIST_DIR}/main/Rrd.h"
  "${CMAKE_CURRENT_LIST_DIR}/main/Log.h"
  "${CMAKE_CURRENT_LIST_DIR}/main/RrdServer.h"
  "${CMAKE_CURRENT_LIST_DIR}/main/RrdClient.h"
  "${CMAKE_CURRENT_LIST_DIR}/main/DataArraySocket.h"
  "${CMAKE_CURRENT_LIST_DIR}/main/DataArrayTcpServer.h"
  "${CMAKE_CURRENT_LIST_DIR}/main/DataArrayTcpClient.h"
  "${CMAKE_CURRENT_LIST_DIR}/main/DataArrayAbstractTcp.h"
  "${CMAKE_CURRENT_LIST_DIR}/main/Task.h"
  "${CMAKE_CURRENT_LIST_DIR}/main/HttpSocket.h"
  "${CMAKE_CURRENT_LIST_DIR}/main/HttpServer.h"
  "${CMAKE_CURRENT_LIST_DIR}/main/MulticastDns.h"
  "${CMAKE_CURRENT_LIST_DIR}/main/mdns-types.h"
  "${CMAKE_CURRENT_LIST_DIR}/main/Instance.h"
  "${CMAKE_CURRENT_LIST_DIR}/main/ApplicationNotifier.h"
  "${CMAKE_CURRENT_LIST_DIR}/main/Version.h"
  "${CMAKE_CURRENT_LIST_DIR}/main/log-types.hpp"

  "${CMAKE_CURRENT_LIST_DIR}/main/AddressResolver.h"
  "${CMAKE_CURRENT_LIST_DIR}/main/SystemProcess.h"
  "${CMAKE_CURRENT_LIST_DIR}/main/FileSystemWatcher.h"
)

set(AsyncFw_MAIN_SOURCES
  "main/ListenSocket.cpp"
  "main/DataArraySocket.cpp"
  "main/DataArrayTcpServer.cpp"
  "main/DataArrayTcpClient.cpp"
  "main/DataArrayAbstractTcp.cpp"
  "main/Rrd.cpp"
  "main/Log.cpp"
  "main/RrdServer.cpp"
  "main/RrdClient.cpp"
  "main/Coroutine.cpp"
  "main/Timer.cpp"
  "main/PollNotifier.cpp"
  "main/File.cpp"
  "main/Cryptor.cpp"
  "main/ThreadPool.cpp"
  "main/Instance.cpp"
  "main/Task.cpp"
  "main/HttpSocket.cpp"
  "main/HttpServer.cpp"
  "main/MulticastDns.cpp"
  "main/ApplicationNotifier.cpp"
  "main/Version.cpp"
  "main/log-types.cpp"
)

if(NOT USE_QAPPLICATION)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(AsyncFw_LINUX_SOURCES
      "linux/FileSystemWatcher.cpp"
    )
  endif()
  if(UNIX)
    set(AsyncFw_POSIX_SOURCES
      "posix/SystemProcess.cpp"
    )
  endif()
else()
  set(AsyncFw_QT_SOURCES
    "qt/FileSystemWatcher.cpp"
    "qt/SystemProcess.cpp"
  )
endif()

if(NOT WIN32 OR WIN32_USE_CARES)
  set(AsyncFw_MAIN_SOURCES ${AsyncFw_MAIN_SOURCES}
    "main/AddressResolver.cpp" #need cares for WIN32 #!!!
  )
endif()

set(AsyncFw_3rdparty_SOURCES
  "3rdparty/mdns/mdns.c"
)

if(NOT PROJECT_IS_TOP_LEVEL)
  set(AsyncFw_CORE_HEADERS ${AsyncFw_CORE_HEADERS} PARENT_SCOPE)
  set(AsyncFw_MAIN_HEADERS ${AsyncFw_MAIN_HEADERS} PARENT_SCOPE)
  set(AsyncFw_INCLUDE ${AsyncFw_INCLUDE} PARENT_SCOPE)
endif()

include_directories(include)
include_directories(.)

set(PROJECT_SOURCES ${AsyncFw_CORE_SOURCES} ${AsyncFw_MAIN_SOURCES} ${AsyncFw_INTERNAL_HEADERS} ${AsyncFw_CORE_HEADERS} ${AsyncFw_MAIN_HEADERS} ${AsyncFw_LINUX_SOURCES} ${AsyncFw_POSIX_SOURCES} ${AsyncFw_QT_SOURCES} ${AsyncFw_3rdparty_SOURCES})

include(GNUInstallDirs)

if(BUILD_SHARED_LIBS AND BUILD_STATIC_LIBS)
  add_library(${AsyncFw_PROJECT_NAME}_objects OBJECT ${PROJECT_SOURCES})
  add_library(${AsyncFw_PROJECT_NAME} SHARED $<TARGET_OBJECTS:${AsyncFw_PROJECT_NAME}_objects>)
  add_library(${AsyncFw_PROJECT_NAME}_static STATIC $<TARGET_OBJECTS:${AsyncFw_PROJECT_NAME}_objects>)
  set_target_properties(${AsyncFw_PROJECT_NAME}_objects PROPERTIES POSITION_INDEPENDENT_CODE ON)
  target_compile_definitions(${AsyncFw_PROJECT_NAME}_objects PRIVATE VERSION_HPP="${CMAKE_CURRENT_BINARY_DIR}/version.hpp" AsyncFw_BUILD_LIBS)
  if(NOT MSVC)
    set_target_properties(${AsyncFw_PROJECT_NAME}_static PROPERTIES OUTPUT_NAME ${AsyncFw_PROJECT_NAME})
  endif()
  target_compile_definitions(${AsyncFw_PROJECT_NAME}_static INTERFACE AsyncFw_STATIC_LIBS)
  install(TARGETS ${AsyncFw_PROJECT_NAME} ${AsyncFw_PROJECT_NAME}_static EXPORT AsyncFw_TARGETS DESTINATION ${CMAKE_INSTALL_LIBDIR})
else()
  if(BUILD_SHARED_LIBS)
    add_library(${AsyncFw_PROJECT_NAME} SHARED ${PROJECT_SOURCES})
  else()
    add_library(${AsyncFw_PROJECT_NAME} STATIC ${PROJECT_SOURCES})
    target_compile_definitions(${AsyncFw_PROJECT_NAME} INTERFACE AsyncFw_STATIC_LIBS)
  endif()
  set_property(TARGET ${AsyncFw_PROJECT_NAME} PROPERTY POSITION_INDEPENDENT_CODE ON)
  target_compile_definitions(${AsyncFw_PROJECT_NAME} PRIVATE VERSION_HPP="${CMAKE_CURRENT_BINARY_DIR}/version.hpp" AsyncFw_BUILD_LIBS)
  install(TARGETS ${AsyncFw_PROJECT_NAME} EXPORT AsyncFw_TARGETS DESTINATION ${CMAKE_INSTALL_LIBDIR})
endif()

if(USE_QAPPLICATION)
  target_link_libraries(${AsyncFw_PROJECT_NAME} Qt6::Core)
  if(BUILD_SHARED_LIBS AND BUILD_STATIC_LIBS)
    target_link_libraries(${AsyncFw_PROJECT_NAME}_objects PRIVATE Qt6::Core)
    target_link_libraries(${AsyncFw_PROJECT_NAME}_static Qt6::Core)
  endif()
endif()

if(NOT WIN32)
  target_link_libraries(${AsyncFw_PROJECT_NAME} z crypto ssl)
  if(BUILD_SHARED_LIBS AND BUILD_STATIC_LIBS)
    target_link_libraries(${AsyncFw_PROJECT_NAME}_static z crypto ssl)
  endif()
  include(CheckSymbolExists)
  list(APPEND CMAKE_REQUIRED_DEFINITIONS -D_GNU_SOURCE)
  check_symbol_exists(pipe2 "unistd.h" HAVE_PIPE2)
  check_symbol_exists(accept4 "sys/socket.h" HAVE_ACCEPT4)
  if(HAVE_PIPE2)
    target_compile_definitions(${AsyncFw_PROJECT_NAME} PRIVATE HAVE_PIPE2)
    if(BUILD_SHARED_LIBS AND BUILD_STATIC_LIBS)
      target_compile_definitions(${AsyncFw_PROJECT_NAME}_objects PRIVATE HAVE_PIPE2)
    endif()
  endif()
  if(HAVE_ACCEPT4)
    target_compile_definitions(${AsyncFw_PROJECT_NAME} PRIVATE HAVE_ACCEPT4)
    if(BUILD_SHARED_LIBS AND BUILD_STATIC_LIBS)
      target_compile_definitions(${AsyncFw_PROJECT_NAME}_objects PRIVATE HAVE_ACCEPT4)
    endif()
  endif()
  target_link_libraries(${AsyncFw_PROJECT_NAME} cares)
  if(BUILD_SHARED_LIBS AND BUILD_STATIC_LIBS)
    target_link_libraries(${AsyncFw_PROJECT_NAME}_static cares)
  endif()
  if(ENABLE_IO_URING)
    target_compile_definitions(${AsyncFw_PROJECT_NAME} PRIVATE IO_URING_WAIT IO_URING_WAKE)
    target_link_libraries(${AsyncFw_PROJECT_NAME} uring)
    if(BUILD_SHARED_LIBS AND BUILD_STATIC_LIBS)
      target_compile_definitions(${AsyncFw_PROJECT_NAME}_objects PRIVATE IO_URING_WAIT IO_URING_WAKE)
      target_link_libraries(${AsyncFw_PROJECT_NAME}_static uring)
    endif()
  endif()
else()
  target_link_libraries(${AsyncFw_PROJECT_NAME} libz libcrypto libssl iphlpapi Ws2_32)
  if(BUILD_SHARED_LIBS AND BUILD_STATIC_LIBS)
    target_link_libraries(${AsyncFw_PROJECT_NAME}_static libz libcrypto libssl iphlpapi Ws2_32)
  endif()
  if(WIN32_USE_CARES)
    target_link_libraries(${AsyncFw_PROJECT_NAME} c-ares::cares)
    if(BUILD_SHARED_LIBS AND BUILD_STATIC_LIBS)
      target_link_libraries(${AsyncFw_PROJECT_NAME}_static c-ares::cares)
    endif()
  endif()
endif()

include(CMakePackageConfigHelpers)
write_basic_package_version_file(
    "AsyncFwConfigVersion.cmake"
    VERSION ${VERSION_STRING}
    COMPATIBILITY AnyNewerVersion)

install(EXPORT AsyncFw_TARGETS FILE AsyncFwTargets.cmake NAMESPACE AsyncFw:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/AsyncFw)
install(FILES ${AsyncFw_CORE_HEADERS} DESTINATION include/AsyncFw/core)
install(FILES ${AsyncFw_MAIN_HEADERS} DESTINATION include/AsyncFw/main)
install(FILES ${AsyncFw_INCLUDE} DESTINATION include/AsyncFw)
install(FILES "${CMAKE_CURRENT_LIST_DIR}/AsyncFwConfig.cmake" "${CMAKE_CURRENT_BINARY_DIR}/AsyncFwConfigVersion.cmake" DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/AsyncFw)

if(NOT AsyncFw_DISABLE_BUILD_TESTS)
  add_definitions(-DENABLE_TESTS)
  add_subdirectory(test)
endif()

if(NOT AsyncFw_DISABLE_BUILD_EXAMPLES)
  add_subdirectory(example/FunctionConnector)
  add_subdirectory(example/ThreadInvoke)
  add_subdirectory(example/ListenSocket)
  add_subdirectory(example/Log)
  add_subdirectory(example/HttpServer)
  add_subdirectory(example/ThreadPool)
  add_subdirectory(example/Timer)
  add_subdirectory(example/ContainerTask)
  add_subdirectory(example/Coroutine)
  add_subdirectory(example/CoroutineTask)
  add_subdirectory(example/CoroutineDeferredTask)
  add_subdirectory(example/CoroutineInvoke)
  add_subdirectory(example/CoroutineWait)
  add_subdirectory(example/MulticastDns)
  add_subdirectory(example/ApplicationNotifier)
  add_subdirectory(example/DataArrayTcp)
  add_subdirectory(example/LogTcp)
  add_subdirectory(example/Cryptor)
  add_subdirectory(example/Instance)
  add_subdirectory(example/DataArray)
  add_subdirectory(example/TlsContext)
  add_subdirectory(example/Cache)
  add_subdirectory(example/Socket)
  add_subdirectory(example/LogHttp)
  if(NOT WIN32 OR WIN32_USE_CARES)
    add_subdirectory(example/HttpSocket)
  endif()
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" OR USE_QAPPLICATION)
    add_subdirectory(example/FileSystemWatcher)
  endif()
  if(NOT WIN32 OR USE_QAPPLICATION)
    add_subdirectory(example/SystemProcess)
    add_subdirectory(example/run-examples)
   endif()
  if(NOT WIN32)
    add_subdirectory(example/Stdin)
    add_subdirectory(example/Uart)
  endif()
  add_subdirectory(example/misc)
endif()
