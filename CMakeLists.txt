cmake_minimum_required(VERSION 3.16)
project(inmarsat-rx C)

set(CMAKE_C_STANDARD 11)
if(NOT CMAKE_BUILD_TYPE)
	set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_C_FLAGS_RELEASE "-O2")
option(NATIVE "Optimise for this CPU (-march=native)" ON)
if(NATIVE)
	add_compile_options(-march=native)
endif()
add_compile_options(-Wall -Wextra -Wno-unused-parameter)

# MSYS2's MSYS or Cygwin compiler builds against a POSIX emulation DLL (msys-2.0.dll, cygwin1.dll):
# it works, but is not a native Windows program. Configure in the UCRT64 shell for that.
if(CMAKE_SYSTEM_NAME MATCHES "MSYS|CYGWIN")
	message(WARNING "Building against the ${CMAKE_SYSTEM_NAME} POSIX layer, not as a native Windows program. "
		"For a native .exe, configure from an MSYS2 UCRT64 shell (compiler /ucrt64/bin/gcc) in a fresh build folder.")
endif()
find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
pkg_check_modules(LIBACARS libacars-2)
pkg_check_modules(LIBAIRSPY libairspy)
pkg_check_modules(LIBHACKRF libhackrf)

# The live page is kept as HTML and embedded at build time.
add_custom_command(
	OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/web_page.c
	COMMAND ${CMAKE_COMMAND} -DIN=${CMAKE_CURRENT_SOURCE_DIR}/src/web_page.html
		-DOUT=${CMAKE_CURRENT_BINARY_DIR}/web_page.c -DNAME=WEB_PAGE -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed.cmake
	DEPENDS src/web_page.html cmake/embed.cmake)
add_custom_command(
	OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/content_page.c
	COMMAND ${CMAKE_COMMAND} -DIN=${CMAKE_CURRENT_SOURCE_DIR}/src/content_page.html
		-DOUT=${CMAKE_CURRENT_BINARY_DIR}/content_page.c -DNAME=CONTENT_PAGE -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed.cmake
	DEPENDS src/content_page.html cmake/embed.cmake)

add_executable(inmarsat-rx
	src/main.c src/channel.c src/dsp.c src/frontend.c src/psk.c src/msk.c src/fec.c
	src/aero.c src/stdc.c src/apps.c src/out.c src/input_file.c src/input_live.c
	src/plans.c src/events.c src/archive.c src/web.c src/scan.c src/cluster.c src/sha256.c src/content.c src/voice_bus.c src/iq_tap.c src/compat.c ${CMAKE_CURRENT_BINARY_DIR}/web_page.c
	${CMAKE_CURRENT_BINARY_DIR}/content_page.c)
target_link_libraries(inmarsat-rx m Threads::Threads)

# Run by tests/run_tests.sh; includes src/stdc.c itself.
add_executable(test-stdc-split tests/test_stdc_split.c src/fec.c)
target_link_libraries(test-stdc-split m)
add_executable(test-aero-cassign tests/test_aero_cassign.c src/fec.c src/voice_bus.c src/out.c src/sha256.c src/compat.c)
target_link_libraries(test-aero-cassign m Threads::Threads)

option(BUILD_VOICE "Build aero-voice-rx voice sidecar" ON)
if(BUILD_VOICE AND NOT WIN32)
	add_custom_command(
		OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/voice_page.c
		COMMAND ${CMAKE_COMMAND} -DIN=${CMAKE_CURRENT_SOURCE_DIR}/src/voice/voice_page.html
			-DOUT=${CMAKE_CURRENT_BINARY_DIR}/voice_page.c -DNAME=VOICE_PAGE -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed.cmake
		DEPENDS src/voice/voice_page.html cmake/embed.cmake)
	add_executable(aero-voice-rx
		src/voice/voice_main.c src/voice/scheduler.c src/voice/c_demod.c src/voice/c_frame.c
		src/voice/vocoder.c src/voice/clip_store.c src/voice/voice_web.c ${CMAKE_CURRENT_BINARY_DIR}/voice_page.c
		src/dsp.c src/fec.c src/aero.c src/iq_tap.c src/out.c src/compat.c)
	target_link_libraries(aero-voice-rx m Threads::Threads ${CMAKE_DL_LIBS})
	add_executable(test-voice-stage2
		tests/test_voice_stage2.c src/voice/scheduler.c src/voice/c_demod.c src/voice/c_frame.c
		src/dsp.c src/fec.c src/aero.c src/iq_tap.c src/out.c src/compat.c)
	target_link_libraries(test-voice-stage2 m Threads::Threads)
	add_library(test-mock-vocoder MODULE tests/mock_vocoder.c)
	target_link_libraries(test-mock-vocoder m)
	add_executable(test-voice-stage3
		tests/test_voice_stage3.c src/voice/vocoder.c src/voice/clip_store.c src/voice/voice_web.c
		src/voice/scheduler.c ${CMAKE_CURRENT_BINARY_DIR}/voice_page.c src/out.c src/compat.c)
	target_link_libraries(test-voice-stage3 m Threads::Threads ${CMAKE_DL_LIBS})
	install(TARGETS aero-voice-rx RUNTIME DESTINATION bin)
endif()
if(WIN32)
	# Windows (MSYS2 / MinGW-w64): Winsock and the system random generator.
	target_link_libraries(inmarsat-rx ws2_32 bcrypt)
	target_link_libraries(test-aero-cassign ws2_32 bcrypt)
	# One self-contained .exe to hand to people without MSYS2: the MinGW runtime and pthreads linked
	# in (optional libraries then need their static .a too).
	option(STATIC "Link the Windows .exe statically" ON)
	if(STATIC AND MINGW)
		target_link_options(inmarsat-rx PRIVATE -static)
	endif()
endif()

if(LIBACARS_FOUND)
	target_compile_definitions(inmarsat-rx PRIVATE HAVE_LIBACARS)
	target_include_directories(inmarsat-rx PRIVATE ${LIBACARS_INCLUDE_DIRS})
	target_link_directories(inmarsat-rx PRIVATE ${LIBACARS_LIBRARY_DIRS})
	target_link_libraries(inmarsat-rx ${LIBACARS_LIBRARIES})
	message(STATUS "libacars-2 found: CPDLC/ADS-C decoding on")
else()
	message(STATUS "libacars-2 not found: building without CPDLC/ADS-C decoding")
endif()

foreach(lib AIRSPY HACKRF)
	if(LIB${lib}_FOUND)
		target_compile_definitions(inmarsat-rx PRIVATE HAVE_${lib})
		target_include_directories(inmarsat-rx PRIVATE ${LIB${lib}_INCLUDE_DIRS})
		target_link_directories(inmarsat-rx PRIVATE ${LIB${lib}_LIBRARY_DIRS})
		target_link_libraries(inmarsat-rx ${LIB${lib}_LIBRARIES})
		message(STATUS "lib${lib} found: live input on")
	else()
		message(STATUS "lib${lib} not found: building without it")
	endif()
endforeach()

install(TARGETS inmarsat-rx RUNTIME DESTINATION bin)
