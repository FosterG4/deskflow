# SPDX-FileCopyrightText: (C) 2024 - 2026 Chris Rizzitello <sithlord48@gmail.com>
# SPDX-FileCopyrightText: (C) 2012 - 2024 Symless Ltd
# SPDX-FileCopyrightText: (C) 2009 - 2012 Nick Bolton
# SPDX-License-Identifier: MIT

if(UNIX AND NOT APPLE)
  include(FindPkgConfig)
  find_package(PkgConfig REQUIRED)

  pkg_check_modules(LIBXKBCOMMON REQUIRED xkbcommon)
  message(STATUS "xkbcommon version: ${LIBXKBCOMMON_VERSION}")

  pkg_check_modules(LIBXKBREGISTRY REQUIRED xkbregistry)
  message(STATUS "xkbregistry version: ${LIBXKBREGISTRY_VERSION}")

  pkg_check_modules(LIBEI REQUIRED QUIET "libei-1.0 >= ${REQUIRED_LIBEI_VERSION}")
  message(STATUS "libei version: ${LIBEI_VERSION}")

  pkg_check_modules(LIBPORTAL REQUIRED QUIET "libportal >= ${REQUIRED_LIBPORTAL_VERSION}")
  message(STATUS "libportal version: ${LIBPORTAL_VERSION}")

  # Check if we have the restore ability in the IC portal
  include(CMakePushCheckState)
  include(CheckSymbolExists)
  cmake_push_check_state(RESET)
  set(CMAKE_REQUIRED_INCLUDES "${CMAKE_REQUIRED_INCLUDES};${LIBPORTAL_INCLUDE_DIRS};")
  set(CMAKE_REQUIRED_LIBRARIES "${CMAKE_REQUIRED_LIBRARIES};${LIBPORTAL_LINK_LIBRARIES};")
  check_symbol_exists(xdp_input_capture_session_get_restore_token "libportal/inputcapture.h" HAVE_IC_RESTORE)
  check_symbol_exists(xdp_session_request_clipboard "libportal/portal-helpers.h;libportal/clipboard.h" HAVE_LP_CLIPBOARD)
  check_symbol_exists(xdp_global_shortcut_new "libportal/globalshortcuts.h" HAVE_LP_SHORTCUTS)
  cmake_pop_check_state()
endif()

if(WIN32)
  set(PLATFORM_SOURCES
    IMSWindowsClipboardFacade.h
    MSWindowsClipboard.cpp
    MSWindowsClipboard.h
    MSWindowsClipboardAnyTextConverter.cpp
    MSWindowsClipboardAnyTextConverter.h
    MSWindowsClipboardBitmapConverter.cpp
    MSWindowsClipboardBitmapConverter.h
    MSWindowsClipboardFacade.cpp
    MSWindowsClipboardFacade.h
    MSWindowsClipboardHTMLConverter.cpp
    MSWindowsClipboardHTMLConverter.h
    MSWindowsClipboardUTF16Converter.cpp
    MSWindowsClipboardUTF16Converter.h
    MSWindowsComputer.cpp
    MSWindowsComputer.h
    MSWindowsDebugOutputter.cpp
    MSWindowsDebugOutputter.h
    MSWindowsDesks.cpp
    MSWindowsDesks.h
    MSWindowsEventQueueBuffer.cpp
    MSWindowsEventQueueBuffer.h
    MSWindowsHook.cpp
    MSWindowsHook.h
    MSWindowsKeyState.cpp
    MSWindowsKeyState.h
    MSWindowsPowerManager.cpp
    MSWindowsPowerManager.h
    MSWindowsProcess.cpp
    MSWindowsProcess.h
    MSWindowsScreenSaver.cpp
    MSWindowsScreenSaver.h
    MSWindowsSession.cpp
    MSWindowsSession.h
    MSWindowsWatchdog.cpp
    MSWindowsWatchdog.h
  )
elseif(APPLE)
  set(PLATFORM_SOURCES
    IOSXKeyResource.cpp
    IOSXKeyResource.h
    OSXAutoTypes.h
    OSXClipboard.cpp
    OSXClipboard.h
    OSXClipboardAnyBitmapConverter.cpp
    OSXClipboardAnyBitmapConverter.h
    OSXClipboardAnyTextConverter.cpp
    OSXClipboardAnyTextConverter.h
    OSXClipboardBMPConverter.cpp
    OSXClipboardBMPConverter.h
    OSXClipboardHTMLConverter.cpp
    OSXClipboardHTMLConverter.h
    OSXClipboardTextConverter.cpp
    OSXClipboardTextConverter.h
    OSXClipboardUTF8Converter.cpp
    OSXClipboardUTF8Converter.h
    OSXClipboardUTF16Converter.cpp
    OSXClipboardUTF16Converter.h
    OSXCocoaApp.h
    OSXCocoaApp.m
    OSXComputer.h
    OSXComputer.mm
    OSXEventQueueBuffer.cpp
    OSXEventQueueBuffer.h
    OSXKeyLayoutResource.cpp
    OSXKeyLayoutResource.h
    OSXKeyState.cpp
    OSXKeyState.h
    OSXMediaKeySupport.h
    OSXMediaKeySupport.m
    OSXPasteboardPeeker.h
    OSXPasteboardPeeker.m
    OSXPowerManager.cpp
    OSXPowerManager.h
    OSXScreenSaver.cpp
    OSXScreenSaver.h
    OSXScreenSaverControl.h
    OSXScreenSaverUtil.h
    OSXScreenSaverUtil.m
  )
elseif(UNIX)
  set(PLATFORM_SOURCES
    XDGPortalRegistry.h
    XDGPowerManager.cpp
    XDGPowerManager.h
    XDGKeyUtil.h
    XDGKeyUtil.cpp
  )
  if (BUILD_X11_SUPPORT)
    configure_file(XWindowsConfig.h.in XWindowsConfig.h @ONLY)
    list(APPEND PLATFORM_SOURCES
      XWindowsClipboard.cpp
      XWindowsClipboard.h
      XWindowsClipboardAnyBitmapConverter.cpp
      XWindowsClipboardAnyBitmapConverter.h
      XWindowsClipboardBMPConverter.cpp
      XWindowsClipboardBMPConverter.h
      XWindowsClipboardHTMLConverter.cpp
      XWindowsClipboardHTMLConverter.h
      XWindowsClipboardTextConverter.cpp
      XWindowsClipboardTextConverter.h
      XWindowsClipboardUCS2Converter.cpp
      XWindowsClipboardUCS2Converter.h
      XWindowsClipboardUTF8Converter.cpp
      XWindowsClipboardUTF8Converter.h
      XWindowsComputer.cpp
      XWindowsComputer.h
      XWindowsEventQueueBuffer.cpp
      XWindowsEventQueueBuffer.h
      XWindowsKeyState.cpp
      XWindowsKeyState.h
      XWindowsScreenSaver.cpp
      XWindowsScreenSaver.h
      XWindowsUtil.cpp
      XWindowsUtil.h
      ${CMAKE_CURRENT_BINARY_DIR}/XWindowsConfig.h
    )
  endif()

  # Server-side input capture for compositors without an InputCapture portal
  # (niri, sway, Hyprland, ...) using wlr-protocols.
  find_program(WAYLAND_SCANNER wayland-scanner)
  pkg_check_modules(WAYLAND_CLIENT QUIET wayland-client)
  if(WAYLAND_SCANNER AND WAYLAND_CLIENT_FOUND)
    set(WLR_PROTOCOLS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/wayland/protocols)
    set(WLR_PROTOCOLS_OUT_DIR ${CMAKE_CURRENT_BINARY_DIR}/wayland-protocols)
    file(MAKE_DIRECTORY ${WLR_PROTOCOLS_OUT_DIR})
    set(WLR_PROTOCOLS
      ext-data-control-v1
      keyboard-shortcuts-inhibit-unstable-v1
      pointer-constraints-unstable-v1
      relative-pointer-unstable-v1
      virtual-keyboard-unstable-v1
      wlr-layer-shell-unstable-v1
      wlr-virtual-pointer-unstable-v1
      xdg-output-unstable-v1
      xdg-shell
    )
    set(WLR_PROTOCOL_SOURCES)
    foreach(WLR_PROTOCOL ${WLR_PROTOCOLS})
      add_custom_command(
        OUTPUT
          ${WLR_PROTOCOLS_OUT_DIR}/${WLR_PROTOCOL}-client-protocol.h
          ${WLR_PROTOCOLS_OUT_DIR}/${WLR_PROTOCOL}-protocol.c
        COMMAND ${WAYLAND_SCANNER} client-header ${WLR_PROTOCOLS_DIR}/${WLR_PROTOCOL}.xml ${WLR_PROTOCOLS_OUT_DIR}/${WLR_PROTOCOL}-client-protocol.h
        COMMAND ${WAYLAND_SCANNER} private-code ${WLR_PROTOCOLS_DIR}/${WLR_PROTOCOL}.xml ${WLR_PROTOCOLS_OUT_DIR}/${WLR_PROTOCOL}-protocol.c
        DEPENDS ${WLR_PROTOCOLS_DIR}/${WLR_PROTOCOL}.xml
        COMMENT "Generating Wayland protocol code for ${WLR_PROTOCOL}"
        VERBATIM
      )
      list(APPEND WLR_PROTOCOL_SOURCES
        ${WLR_PROTOCOLS_OUT_DIR}/${WLR_PROTOCOL}-client-protocol.h
        ${WLR_PROTOCOLS_OUT_DIR}/${WLR_PROTOCOL}-protocol.c
      )
    endforeach()
    message(STATUS "Enabling Wayland wlr server backend (wayland-client ${WAYLAND_CLIENT_VERSION})")
    list(APPEND PLATFORM_SOURCES
      WlrComputer.cpp
      WlrComputer.h
      WlrEventQueueBuffer.cpp
      WlrEventQueueBuffer.h
      ${WLR_PROTOCOL_SOURCES}
    )
  else()
    message(STATUS "wayland-client or wayland-scanner not found, Wayland wlr server backend disabled")
  endif()

  if(LIBEI_FOUND)
    list(APPEND PLATFORM_SOURCES
      EiClipboard.cpp
      EiClipboard.h
      EiComputer.cpp
      EiComputer.h
      EiEventQueueBuffer.cpp
      EiEventQueueBuffer.h
      EiKeyState.cpp
      EiKeyState.h
    )
    # The Portal sources also require EI.
    if(LIBPORTAL_FOUND)
      list(APPEND PLATFORM_SOURCES
        PortalInputCapture.cpp
        PortalInputCapture.h
        PortalRemoteDesktop.cpp
        PortalRemoteDesktop.h
      )
      if(HAVE_LP_CLIPBOARD)
        list(APPEND PLATFORM_SOURCES
          PortalClipboard.cpp
          PortalClipboard.h
        )
      endif()
      if(HAVE_LP_SHORTCUTS)
        list(APPEND PLATFORM_SOURCES
          PortalGlobalShortcuts.cpp
          PortalGlobalShortcuts.h
        )
      endif()
    endif()
  endif()
endif()

# wayland.h is included to check for wayland support
add_library(platform STATIC ${PLATFORM_SOURCES})

target_link_libraries(platform PUBLIC client ${libs})

if(UNIX)
  target_link_libraries(platform PRIVATE net app)

  if(APPLE)
    find_library(COCOA_LIBRARY Cocoa)
    target_link_libraries(platform PUBLIC ${COCOA_LIBRARY})
  else()
    if(${LIBXKBCOMMON_VERSION} VERSION_GREATER_EQUAL "1.10")
      target_compile_definitions(platform PRIVATE HAVE_XKB_KEYMAP_MOD_GET_MASK=1)
    endif()
    target_compile_definitions(platform PUBLIC WINAPI_LIBEI WINAPI_LIBPORTAL)
    if (WLR_PROTOCOL_SOURCES)
      target_compile_definitions(platform PUBLIC WINAPI_WAYLAND_WLR)
      target_include_directories(platform PRIVATE ${WLR_PROTOCOLS_OUT_DIR} ${WAYLAND_CLIENT_INCLUDE_DIRS})
      target_link_libraries(platform PRIVATE ${WAYLAND_CLIENT_LINK_LIBRARIES})
    endif()
    if (HAVE_IC_RESTORE)
      target_compile_definitions(platform PUBLIC HAVE_LIBPORTAL_INPUTCAPTURE_RESTORE)
    endif()
    if (HAVE_LP_CLIPBOARD)
      target_compile_definitions(platform PUBLIC HAVE_LIBPORTAL_CLIPBOARD)
    endif()
    if (HAVE_LP_SHORTCUTS)
      target_compile_definitions(platform PUBLIC HAVE_LIBPORTAL_SHORTCUTS)
    endif()
    target_include_directories(platform
      PUBLIC
        ${LIBEI_INCLUDE_DIRS}
        ${LIBPORTAL_INCLUDE_DIRS}
        ${LIBXKBCOMMON_INCLUDE_DIRS}
        ${LIBXKBREGISTRY_INCLUDE_DIRS}
      )
    target_link_libraries(platform
      PUBLIC
        Qt6::DBus
        ${LIBXKBREGISTRY_LINK_LIBRARIES}
      PRIVATE
        Qt6::Gui
        ${LIBXKBCOMMON_LINK_LIBRARIES}
        ${LIBEI_LINK_LIBRARIES} ${LIBPORTAL_LINK_LIBRARIES}
      )
  endif()
endif()
