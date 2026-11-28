# cmake -DOUT=<header> -DSRCS=<file;file;...> -P maxwell_src_id.cmake: writes OUT with
#   #define MAXWELL_SRC_ID "<16 hex digits>"
# the first 16 hex digits of a SHA-256 over the translator's sources (runtime/nvn/maxwell/*.c, *.h) in name order -
# the version of the GLSL disk cache (maxwell/translate.c glc_build). The file is rewritten only when the id changes.
list(SORT SRCS)
set(all "")
foreach(f IN LISTS SRCS)
    file(SHA256 "${f}" h)
    get_filename_component(n "${f}" NAME)
    string(APPEND all "${n}:${h}\n")
endforeach()
string(SHA256 id "${all}")
string(SUBSTRING "${id}" 0 16 id)
set(text "#define MAXWELL_SRC_ID \"${id}\"\n")
if(EXISTS "${OUT}")
    file(READ "${OUT}" old)
endif()
if(NOT "${old}" STREQUAL "${text}")
    file(WRITE "${OUT}" "${text}")
endif()
