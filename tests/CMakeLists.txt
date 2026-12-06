# Unit tests always run under ctest; integration needs the live service
# (it SKIPs with exit 0 when the service or key is unavailable).
add_executable(unit_tests test_wav.cpp)
target_include_directories(unit_tests PRIVATE ${CMAKE_SOURCE_DIR}/demo/src)
target_compile_options(unit_tests PRIVATE -Wall -Wextra)
add_test(NAME unit COMMAND unit_tests)
set_tests_properties(unit PROPERTIES LABELS unit)

add_executable(unit_audio_format test_audio_format.cpp ../src/audio_format.cpp)
target_include_directories(unit_audio_format PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_options(unit_audio_format PRIVATE -Wall -Wextra)
add_test(NAME unit_audio_format COMMAND unit_audio_format)

add_executable(unit_speech_queue test_speech_queue.cpp ../src/speech_queue.cpp ../src/audio_format.cpp)
target_include_directories(unit_speech_queue PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_options(unit_speech_queue PRIVATE -Wall -Wextra)
add_test(NAME unit_speech_queue COMMAND unit_speech_queue)

add_executable(unit_text_chunk test_text_chunk.cpp ../src/text_chunk.cpp)
target_include_directories(unit_text_chunk PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_options(unit_text_chunk PRIVATE -Wall -Wextra)
add_test(NAME unit_text_chunk COMMAND unit_text_chunk)
set_tests_properties(unit_audio_format unit_text_chunk unit_speech_queue PROPERTIES LABELS unit)

find_program(BASH_PROGRAM bash)
if(BASH_PROGRAM)
  add_test(NAME integration COMMAND ${BASH_PROGRAM} ${CMAKE_CURRENT_SOURCE_DIR}/integration.sh)
  set_tests_properties(integration PROPERTIES LABELS integration)
endif()

find_program(PYTHON3_PROGRAM python3)
find_program(FFMPEG_PROGRAM ffmpeg)
if(PYTHON3_PROGRAM AND FFMPEG_PROGRAM)
  add_test(NAME speech_api_integration
    COMMAND ${PYTHON3_PROGRAM} ${CMAKE_CURRENT_SOURCE_DIR}/speech_api_integration.py
            $<TARGET_FILE:chimpflow> --ffmpeg ${FFMPEG_PROGRAM})
  set_tests_properties(speech_api_integration PROPERTIES LABELS integration TIMEOUT 90)
endif()
