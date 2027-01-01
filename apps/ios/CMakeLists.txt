# SPDX-License-Identifier: Apache-2.0
# The iOS player (ADR-2608): an .app bundle that runs an exported game on SDL_GPU's Metal back end.
# GAMUT_IOS_GAME is an exported game folder (`gamut export MyGame --out MyGame-export --target all`,
# the folder holding game/game.vpak); its "game" folder is copied into the bundle as a resource.
# Without it the bundle is built with no game, which is enough to check that the engine compiles.
set(GAMUT_IOS_GAME "" CACHE PATH "Exported game folder to bundle into the iOS app (holds game/game.vpak)")
set(GAMUT_IOS_BUNDLE_ID "dev.gamut.player" CACHE STRING "CFBundleIdentifier of the iOS app")
set(GAMUT_IOS_APP_NAME "Gamut Game" CACHE STRING "Name shown under the app icon")
set(GAMUT_IOS_MIN_VERSION "16.0" CACHE STRING "Lowest iOS version the app installs on")

add_executable(gamut_ios MACOSX_BUNDLE main.cpp)
target_link_libraries(gamut_ios PRIVATE GAMUT::Player GAMUT::Platform GAMUT::Core SDL3::SDL3)
gamut_configure_target(gamut_ios)
configure_file(Info.plist.in "${CMAKE_CURRENT_BINARY_DIR}/Info.plist.in" @ONLY)
set_target_properties(gamut_ios PROPERTIES
    OUTPUT_NAME GamutGame
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/ios"
    MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_BINARY_DIR}/Info.plist.in"
    MACOSX_BUNDLE_GUI_IDENTIFIER "${GAMUT_IOS_BUNDLE_ID}"
    MACOSX_BUNDLE_BUNDLE_NAME "${GAMUT_IOS_APP_NAME}"
    MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
    MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
    XCODE_ATTRIBUTE_PRODUCT_BUNDLE_IDENTIFIER "${GAMUT_IOS_BUNDLE_ID}"
    XCODE_ATTRIBUTE_TARGETED_DEVICE_FAMILY "1,2"
    XCODE_ATTRIBUTE_IPHONEOS_DEPLOYMENT_TARGET "${GAMUT_IOS_MIN_VERSION}")
if(GAMUT_IOS_GAME)
    if(NOT EXISTS "${GAMUT_IOS_GAME}/game/game.vpak")
        message(FATAL_ERROR "GAMUT_IOS_GAME='${GAMUT_IOS_GAME}' has no game/game.vpak; pass the folder `gamut export` wrote")
    endif()
    # Ninja/Makefiles put bundle contents at the .app root on iOS (a flat bundle).
    add_custom_command(TARGET gamut_ios POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E rm -rf "$<TARGET_BUNDLE_CONTENT_DIR:gamut_ios>/game"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${GAMUT_IOS_GAME}/game" "$<TARGET_BUNDLE_CONTENT_DIR:gamut_ios>/game"
        COMMENT "Bundling ${GAMUT_IOS_GAME}/game into the iOS app")
endif()
