# SPDX-License-Identifier: GPL-2.0-or-later
# Clang otherwise merges most computed gotos even with machine tail merging off.
function(pinecone_configure_c_dispatch)
    if(NOT TARGET pinecone_c_engine OR NOT CMAKE_C_COMPILER_ID STREQUAL "AppleClang")
        return()
    endif()
    set_property(SOURCE "${PINECONE_SOURCE_DIR}/Dependencies/Pinecone64/Sources/ARM64VizNative/ARM64VizNative.c"
        TARGET_DIRECTORY pinecone_c_engine APPEND PROPERTY COMPILE_OPTIONS
        -mllvm -tail-dup-succ-size=128
        -mllvm -tail-dup-pred-size=128
        -mllvm -tail-dup-indirect-size=32)
endfunction()

cmake_language(DEFER CALL pinecone_configure_c_dispatch)
