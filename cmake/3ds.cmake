# 3DS toolchain: devkitARM and libctru, used directly. devkitPro's own CMake files want the
# CMake of their MSYS2 on Windows; this one works with any CMake, on any system.
#
#   cmake -S . -B build/3ds -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/3ds.cmake
#
# DEVKITPRO (environment) points to the devkitPro installation, /opt/devkitpro by default.

set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_SYSTEM_PROCESSOR armv6k)
set(NINTENDO_3DS TRUE)

if(DEFINED ENV{DEVKITPRO})
    file(TO_CMAKE_PATH "$ENV{DEVKITPRO}" DEVKITPRO)
else()
    set(DEVKITPRO "/opt/devkitpro")
endif()
set(DEVKITARM "${DEVKITPRO}/devkitARM")
if(CMAKE_HOST_WIN32)
    set(_exe ".exe")
endif()

set(CMAKE_C_COMPILER "${DEVKITARM}/bin/arm-none-eabi-gcc${_exe}")
set(CMAKE_ASM_COMPILER "${DEVKITARM}/bin/arm-none-eabi-gcc${_exe}")
set(CMAKE_AR "${DEVKITARM}/bin/arm-none-eabi-gcc-ar${_exe}" CACHE FILEPATH "")
set(CMAKE_RANLIB "${DEVKITARM}/bin/arm-none-eabi-gcc-ranlib${_exe}" CACHE FILEPATH "")

# The 3DS's ARM11: ARMv6K with VFPv2, thread pointer read in software (as libctru does).
set(_arch "-march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft")
set(CMAKE_C_FLAGS_INIT "${_arch} -mword-relocations -ffunction-sections -D__3DS__ -isystem ${DEVKITPRO}/libctru/include")
# 3dsx.specs is libctru's link script for any application, the .cia's ELF included.
set(CMAKE_EXE_LINKER_FLAGS_INIT "${_arch} -specs=3dsx.specs -L${DEVKITPRO}/libctru/lib -Wl,--gc-sections")
set(CMAKE_C_STANDARD_LIBRARIES "-lctru -lm")
set(CMAKE_EXECUTABLE_SUFFIX ".elf")

set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
set(CMAKE_FIND_ROOT_PATH "${DEVKITARM}" "${DEVKITPRO}/libctru")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
