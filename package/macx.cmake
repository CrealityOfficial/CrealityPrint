set(App_Name CrealityPrint.app)
set(BUNDLE_NAME CrealityPrint)
set(App_Volumn_Name "Creality Print App")
SET(CPACK_GENERATOR "DragNDrop")
set(CPACK_SYSTEM_NAME "MacOS") 
set(CMAKE_OSX_DEPLOYMENT_TARGET "10.15" CACHE STRING "Minimum OS X deployment version" FORCE)
set(OSX_CODESIGN_IDENTITY "Developer ID Application" CACHE STRING "Identity to use for code signing")
set(CPACK_PACKAGE_FILE_NAME "${PROCESS_NAME}-${CREALITYPRINT_VERSION}-macx-${CMAKE_OSX_ARCHITECTURES}-${PROJECT_VERSION_EXTRA}")
message(STATUS "CMAKE_OSX_DEPLOYMENT_TARGET -> 10.15")

message(STATUS "CPACK_PACKAGING_INSTALL_PREFIX=${CPACK_PACKAGING_INSTALL_PREFIX}")

message(STATUS "CPACK_OUTPUT_FILE_PREFIX=${CPACK_OUTPUT_FILE_PREFIX}")
message(STATUS "CMAKE_INSTALL_PREFIX=${CMAKE_INSTALL_PREFIX}    BUNDLE_NAME=${BUNDLE_NAME}  App_Name=${App_Name} MACPASS=$ENV{MACPASS}")
# Append Qt's lib folder which is two levels above Qt5Widgets_DIR
include(InstallRequiredSystemLibraries)
set(CPACK_CODESIGN_PATH "\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}")

install(CODE "execute_process(COMMAND codesign --timestamp --force --options=runtime -s \"${OSX_CODESIGN_IDENTITY}\" --deep \"${CPACK_CODESIGN_PATH}/${BUNDLE_NAME}.app\"
    RESULT_VARIABLE codesign_result)
if(NOT \"\${codesign_result}\" STREQUAL \"0\")
    message(FATAL_ERROR \"macOS code signing failed: \${codesign_result}\")
endif()" COMPONENT MacDistribution)
install(CODE "execute_process(COMMAND bash \"${CMAKE_CURRENT_SOURCE_DIR}/macx/Notarized-script.sh\" \"${CPACK_CODESIGN_PATH}\" \"${BUNDLE_NAME}\" \"tezj-lkmk-bbce-luax\"
    RESULT_VARIABLE notarization_result)
if(NOT \"\${notarization_result}\" STREQUAL \"0\")
    message(FATAL_ERROR \"macOS notarization failed: \${notarization_result}\")
endif()" COMPONENT MacDistribution)

set(CPACK_DMG_VOLUME_NAME ${App_Volumn_Name})
set(CPACK_DMG_BACKGROUND_IMAGE "${CMAKE_CURRENT_SOURCE_DIR}/macx/CMakeDMGBackground.tif")
# CPack mounts each DMG before running the setup script. Build the background
# references on that volume so they stay valid without a Finder session.
find_program(DMG_PYTHON NAMES python3 REQUIRED)
configure_file(macx/CMakeDMGSetup.scpt "${CMAKE_CURRENT_BINARY_DIR}/CMakeDMGSetup.scpt" @ONLY)
set(CPACK_DMG_DS_STORE_SETUP_SCRIPT "${CMAKE_CURRENT_BINARY_DIR}/CMakeDMGSetup.scpt")

# Match the app name in the layout after signing and stapling the staged bundle.
install(CODE "file(RENAME \"${CPACK_CODESIGN_PATH}/${BUNDLE_NAME}.app\"
                           \"${CPACK_CODESIGN_PATH}/Creality Print.app\")" COMPONENT MacDistribution)
# Thin DMGs install the application and its signing step together.
set(CPACK_MONOLITHIC_INSTALL ON)
include(CPack)

