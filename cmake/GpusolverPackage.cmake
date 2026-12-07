# Distributable packaging (S3a):
#   macOS: signed iSolver.app bundle (ad-hoc by default via GPUSOLVER_CODESIGN_IDENTITY="-") + isolver CLI,
#          archived via `cpack -G ZIP`. Notarization hook: packaging/macos/notarize.sh.
#   Linux: relocatable tarball (bin/isolver-gui, bin/isolver, share/isolver/templates, share/applications/
#          isolver.desktop, LICENSE.md, THIRD_PARTY_NOTICES.txt, README.txt) with $ORIGIN-relative RPATH,
#          archived via `cpack -G TGZ`.
#
# Included from the top-level CMakeLists.txt after GpusolverGui.

if(APPLE)
  set(GPUSOLVER_CODESIGN_IDENTITY "-" CACHE STRING
    "macOS codesign identity ('-' for ad-hoc signing, '' to skip, or a Developer ID Application identity)")
  option(GPUSOLVER_CODESIGN_HARDENED_RUNTIME
    "Enable macOS Hardened Runtime (--options runtime) during code signing (for Developer ID / notarization)" OFF)
endif()

if(TARGET isolver_gui)
  if(APPLE)
    # Bundle LICENSE.md and THIRD_PARTY_NOTICES.txt inside iSolver.app/Contents/Resources/.
    set(_gs_mac_notices
      "${PROJECT_SOURCE_DIR}/LICENSE.md"
      "${PROJECT_SOURCE_DIR}/packaging/THIRD_PARTY_NOTICES.txt")
    target_sources(isolver_gui PRIVATE ${_gs_mac_notices})
    set_source_files_properties(${_gs_mac_notices} PROPERTIES MACOSX_PACKAGE_LOCATION Resources)

    # Ad-hoc (or Developer ID) code signing after building iSolver.app.
    if(NOT GPUSOLVER_CODESIGN_IDENTITY STREQUAL "")
      set(_gs_sign_args --force --deep)
      if(GPUSOLVER_CODESIGN_HARDENED_RUNTIME OR NOT GPUSOLVER_CODESIGN_IDENTITY STREQUAL "-")
        list(APPEND _gs_sign_args --options runtime)
      endif()
      if(NOT GPUSOLVER_CODESIGN_IDENTITY STREQUAL "-")
        list(APPEND _gs_sign_args --timestamp)
      endif()
      list(APPEND _gs_sign_args --sign "${GPUSOLVER_CODESIGN_IDENTITY}")
      add_custom_command(TARGET isolver_gui POST_BUILD
        COMMAND codesign ${_gs_sign_args} "$<TARGET_BUNDLE_DIR:isolver_gui>"
        COMMENT "Code signing iSolver.app (identity: ${GPUSOLVER_CODESIGN_IDENTITY})"
        VERBATIM)
    endif()

    install(TARGETS isolver_gui BUNDLE DESTINATION . COMPONENT isolver)
    # Include generated Rust crate notices (tools/packaging/rust_notices.sh) inside the bundle when present,
    # BEFORE re-signing so the signature seals it.
    install(FILES "${CMAKE_BINARY_DIR}/THIRD_PARTY_NOTICES_RUST.txt"
      DESTINATION iSolver.app/Contents/Resources COMPONENT isolver OPTIONAL)
    if(NOT GPUSOLVER_CODESIGN_IDENTITY STREQUAL "")
      # Re-sign the staged bundle during install / CPack so any copied resources and permissions are sealed.
      set(_gs_install_sign_opts "--force --deep")
      if(GPUSOLVER_CODESIGN_HARDENED_RUNTIME OR NOT GPUSOLVER_CODESIGN_IDENTITY STREQUAL "-")
        string(APPEND _gs_install_sign_opts " --options runtime")
      endif()
      if(NOT GPUSOLVER_CODESIGN_IDENTITY STREQUAL "-")
        string(APPEND _gs_install_sign_opts " --timestamp")
      endif()
      install(CODE "
        set(_bundle \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/iSolver.app\")
        if(EXISTS \"\${_bundle}\")
          execute_process(
            COMMAND codesign ${_gs_install_sign_opts} --sign \"${GPUSOLVER_CODESIGN_IDENTITY}\" \"\${_bundle}\"
            RESULT_VARIABLE _rc)
          if(NOT _rc EQUAL 0)
            message(FATAL_ERROR \"codesign failed on \${_bundle} (exit \${_rc})\")
          endif()
        endif()
      " COMPONENT isolver)
    endif()
  else()
    # Relocatable Linux install: $ORIGIN-relative RPATH.
    set_target_properties(isolver_gui PROPERTIES
      INSTALL_RPATH "\$ORIGIN:\$ORIGIN/../lib")
    install(TARGETS isolver_gui RUNTIME DESTINATION bin COMPONENT isolver)

    file(GLOB _gs_pkg_templates "${PROJECT_SOURCE_DIR}/schemas/examples/*.ispot")
    install(FILES ${_gs_pkg_templates} DESTINATION share/isolver/templates COMPONENT isolver)
    install(FILES "${PROJECT_SOURCE_DIR}/packaging/linux/isolver.desktop" DESTINATION share/applications COMPONENT isolver)
    install(FILES "${PROJECT_SOURCE_DIR}/packaging/linux/README.txt" DESTINATION . COMPONENT isolver)
    install(FILES
      "${PROJECT_SOURCE_DIR}/LICENSE.md"
      "${PROJECT_SOURCE_DIR}/packaging/THIRD_PARTY_NOTICES.txt"
      DESTINATION share/doc/isolver COMPONENT isolver)
    install(FILES "${CMAKE_BINARY_DIR}/THIRD_PARTY_NOTICES_RUST.txt"
      DESTINATION share/doc/isolver COMPONENT isolver OPTIONAL)
  endif()
endif()

if(TARGET isolver)
  if(NOT APPLE)
    set_target_properties(isolver PROPERTIES
      INSTALL_RPATH "\$ORIGIN:\$ORIGIN/../lib")
  endif()
  install(TARGETS isolver RUNTIME DESTINATION bin COMPONENT isolver)
  if(APPLE AND NOT GPUSOLVER_CODESIGN_IDENTITY STREQUAL "")
    install(CODE "
      set(_cli \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/bin/isolver\")
      if(EXISTS \"\${_cli}\")
        execute_process(
          COMMAND codesign ${_gs_install_sign_opts} --sign \"${GPUSOLVER_CODESIGN_IDENTITY}\" \"\${_cli}\"
          RESULT_VARIABLE _rc)
        if(NOT _rc EQUAL 0)
          message(FATAL_ERROR \"codesign failed on \${_cli} (exit \${_rc})\")
        endif()
      endif()
    " COMPONENT isolver)
  endif()
endif()

# Top-level license and third-party notices in every archive.
install(FILES
  "${PROJECT_SOURCE_DIR}/LICENSE.md"
  "${PROJECT_SOURCE_DIR}/packaging/THIRD_PARTY_NOTICES.txt"
  DESTINATION . COMPONENT isolver)
install(FILES "${CMAKE_BINARY_DIR}/THIRD_PARTY_NOTICES_RUST.txt"
  DESTINATION . COMPONENT isolver OPTIONAL)

# CPack configuration: package ONLY our `isolver` component (never fetched third-party headers/libs).
set(CPACK_PACKAGE_NAME "iSolver")
set(CPACK_PACKAGE_VENDOR "gpusolver")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Heads-up NLHE postflop solver (iSolver)")
set(CPACK_RESOURCE_FILE_LICENSE "${PROJECT_SOURCE_DIR}/LICENSE.md")
set(CPACK_INSTALL_CMAKE_PROJECTS "${CMAKE_BINARY_DIR};${PROJECT_NAME};isolver;/")
set(_gs_arch "${CMAKE_SYSTEM_PROCESSOR}")
if(APPLE)
  set(CPACK_GENERATOR "ZIP")
  set(CPACK_PACKAGE_FILE_NAME "iSolver-${PROJECT_VERSION}-macOS-${_gs_arch}")
else()
  set(CPACK_GENERATOR "TGZ")
  set(CPACK_PACKAGE_FILE_NAME "iSolver-${PROJECT_VERSION}-Linux-${_gs_arch}")
endif()
set(CPACK_INCLUDE_TOPLEVEL_DIRECTORY ON)
include(CPack)
