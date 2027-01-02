# Copies every DLL beside the engine library to the directory of the CLI:
#
#   cmake -DFROM=<engine directory> -DTO=<CLI directory> -P CopyEngineDlls.cmake
#
# $<TARGET_RUNTIME_DLLS> misses a DLL that only another DLL imports when its CMake target
# does not name the DLL file. zlib, which HDF5 imports, is one: ZLIB::ZLIB names only the
# import library. vcpkg puts all of them beside the engine when it links.
file(GLOB _dlls "${FROM}/*.dll")
file(COPY ${_dlls} DESTINATION "${TO}")
