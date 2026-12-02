# Runs a DOL in place of the running program, with arguments, see dolboot.h
enable_language(ASM)
find_package(libogc CONFIG REQUIRED)

add_library(GCDolBoot STATIC stub.S)
target_include_directories(GCDolBoot PUBLIC include)
target_link_libraries(GCDolBoot PUBLIC libogc::libogc)
