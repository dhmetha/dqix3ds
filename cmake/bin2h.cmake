# A binary file as a C array: cmake -DIN=<file> -DOUT=<header> -DNAME=<array> -P bin2h.cmake
file(READ "${IN}" hex HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," bytes "${hex}")
file(WRITE "${OUT}" "/* Generated from ${IN} by cmake/bin2h.cmake. */\nstatic unsigned char ${NAME}[] __attribute__((aligned(4))) = {${bytes}};\n")
