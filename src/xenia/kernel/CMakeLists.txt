add_library(xenia-kernel STATIC)
# Recursive, so a new .cc anywhere under kernel/ is picked up - but the glob
# runs at CONFIGURE time, not build time. Adding a file does not re-run CMake
# by itself; touching this file does.
xe_platform_sources(xenia-kernel ${CMAKE_CURRENT_SOURCE_DIR} RECURSIVE)
# touched to re-run the glob for xam/xui_font.cc, xui_runtime.cc, xui_draw.cc,
# xui_overlay.cc, xui_assets.cc, xui_keyboard.cc, xui_keyboard_backend.cc,
# xui_avatar.cc, xui_scene_draw.cc, xam/xam_system_title.cc, xam_ui_new.cc and
# xam/avatar_editor/ - navigation, scene, component_collection, asset_tile and
# editor_app, plus editor_session, editor_render and editor_input - added
# 2026-09-17, plus editor_render.cc, xam/xui_timeline.cc, xam/xui_lua.cc and
# xam/xui_scene_screen.cc, and util/played_db.cc plus xam/xui_game_library.cc
# added 2026-09-19, plus xam/xam_uri.cc added 2026-09-19, plus
# xboxkrnl/xboxkrnl_usermode.cc added 2026-10-28, plus
# xam/xui_create_profile.cc and xam/system_ui_host.cc added 2026-12-28

if(WIN32)
  set(XE_XNA_PAYLOAD_MODE resource)
else()
  set(XE_XNA_PAYLOAD_MODE array)
endif()
set(XE_XNA_PAYLOAD_CC ${CMAKE_CURRENT_BINARY_DIR}/xna_host_payload.cc)
set(XE_XNA_PAYLOAD_RC ${CMAKE_CURRENT_BINARY_DIR}/xna_host_payload.rc)
set(XE_XNA_PAYLOAD_SCRIPT ${CMAKE_CURRENT_SOURCE_DIR}/xna/embed_host_payload.cmake)
set_property(GLOBAL PROPERTY XE_XNA_PAYLOAD_RC ${XE_XNA_PAYLOAD_RC})

file(GLOB XE_SYSTEM_FONTS CONFIGURE_DEPENDS
     ${PROJECT_SOURCE_DIR}/assets/system_font/*.xtt)
set(XE_XNA_PAYLOAD_ENTRIES "")
foreach(system_font IN LISTS XE_SYSTEM_FONTS)
  get_filename_component(font_name ${system_font} NAME)
  list(APPEND XE_XNA_PAYLOAD_ENTRIES fonts/${font_name}=${system_font})
endforeach()
string(JOIN "," XE_XNA_PAYLOAD_FILES ${XE_XNA_PAYLOAD_ENTRIES})

add_custom_command(
  OUTPUT ${XE_XNA_PAYLOAD_CC} ${XE_XNA_PAYLOAD_RC}
  COMMAND ${CMAKE_COMMAND}
          "-DFILES=${XE_XNA_PAYLOAD_FILES}"
          -DVERSION=fonts
          -DMODE=${XE_XNA_PAYLOAD_MODE}
          -DOUTPUT=${XE_XNA_PAYLOAD_CC}
          -DRC_OUTPUT=${XE_XNA_PAYLOAD_RC}
          -P ${XE_XNA_PAYLOAD_SCRIPT}
  DEPENDS ${XE_XNA_PAYLOAD_SCRIPT} ${XE_SYSTEM_FONTS}
  COMMENT "Embedding the stand-in system fonts"
  VERBATIM
)
target_sources(xenia-kernel PRIVATE ${XE_XNA_PAYLOAD_CC})

target_compile_definitions(xenia-kernel PRIVATE WITH_GZFILEOP)
target_include_directories(xenia-kernel PRIVATE
  ${PROJECT_SOURCE_DIR}/third_party/Vulkan-Headers/include
  ${PROJECT_SOURCE_DIR}/third_party/glslang
  ${PROJECT_SOURCE_DIR}/third_party/FFmpeg
  ${PROJECT_SOURCE_DIR}/third_party/ffmpeg-xenia
)
if(XE_TARGET_X86_64)
  target_compile_definitions(xenia-kernel PRIVATE
    X86_FEATURES
    X86_HAVE_XSAVE_INTRIN
    X86_SSE2
    X86_SSSE3
    X86_SSE42
    X86_AVX2
    X86_AVX512
    X86_AVX512VNNI
    X86_PCLMULQDQ_CRC
    X86_VPCLMULQDQ_CRC
    CURL_STATICLIB
    MINIUPNP_STATICLIB
  )
endif()
target_link_libraries(xenia-kernel PUBLIC
  aes_128 fmt lua sqlite zlib-ng pugixml libcurl miniupnp xenia-apu xenia-base xenia-cpu xenia-gpu xenia-hid xenia-vfs xenia-app-discord
  xenia-ui-vulkan
)
if(WIN32)
  target_link_libraries(xenia-kernel PUBLIC xenia-ui-d3d12)
endif()
xe_target_defaults(xenia-kernel)

if(XENIA_BUILD_TESTS)
  set(CMAKE_FOLDER "tests")
  add_subdirectory(testing)
endif()
