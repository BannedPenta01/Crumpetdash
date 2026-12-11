cmake_minimum_required(VERSION 3.20)
project(superslam_recomp C CXX)

# gcn-recomp supplies the Gekko translator, GameCube runtime and native frontends.
add_subdirectory(vendor/gcn-recomp)

gcn_add_game(
  NAME     superslam
  TITLE    "Shrek SuperSlam"
  LABEL    "SuperSlam Recomp (Experimental)"
  DISC_ID  G2RE52
  DOL_SHA1 635ca20e373084001c17f305e7cec10de19d7514
  SYMBOLS  ${CMAKE_SOURCE_DIR}/analysis/symbols.txt
  TABLES   ${CMAKE_SOURCE_DIR}/recomp
  # Initial assumption for benchmark reporting only; the game's actual rate is unmeasured.
  FPS      60
)

# The upstream Android option creates an OpenXR headset app. This is the separate
# NativeActivity phone shell, with the same runtime, real GL ES renderer and AAudio.
if(ANDROID AND GCN_HAVE_GAME_ISO)
  set(SUPERSLAM_ANDROID_DIR ${CMAKE_SOURCE_DIR}/android)
  set(SUPERSLAM_ANDROID_DEFS ${GCN_GAME_DEFS} ${GCN_GL_DEFS} GCN_LOG_TAG="superslam")
  list(FILTER SUPERSLAM_ANDROID_DEFS EXCLUDE REGEX "^GCN_DEFAULT_ISO=")

  add_library(superslam SHARED
    ${SUPERSLAM_ANDROID_DIR}/phone_main.cpp
    ${SUPERSLAM_ANDROID_DIR}/overlay.cpp
    ${SUPERSLAM_ANDROID_DIR}/font.cpp
    ${SUPERSLAM_ANDROID_DIR}/touch_input.cpp
    ${SUPERSLAM_ANDROID_DIR}/native_glue.cpp
    ${GCN_AUDIO_SOURCES}
    ${CMAKE_SOURCE_DIR}/vendor/gcn-recomp/android/audio_aaudio.cpp
    ${GCN_RENDER_SOURCES}
    ${GCN_GLAD_SOURCE}
  )
  target_compile_features(superslam PRIVATE cxx_std_20)
  set_target_properties(superslam PROPERTIES CXX_STANDARD_REQUIRED ON POSITION_INDEPENDENT_CODE ON)
  target_include_directories(superslam PRIVATE
    ${SUPERSLAM_ANDROID_DIR}
    ${GCN_RT}
    ${GCN_GEN_DIR}
    ${GCN_GLAD_INCLUDE_DIR}
  )
  target_compile_options(superslam PRIVATE ${GCN_RUNTIME_WARNINGS})
  target_compile_definitions(superslam PRIVATE ${SUPERSLAM_ANDROID_DEFS} GCN_DEFAULT_ISO="")
  target_link_libraries(superslam PRIVATE gcn_core game_recomp gcn_zstd EGL android log aaudio)
  # NativeActivity finds this exported entry point in our project-specific glue.
  target_link_options(superslam PRIVATE -u ANativeActivity_onCreate)
endif()
