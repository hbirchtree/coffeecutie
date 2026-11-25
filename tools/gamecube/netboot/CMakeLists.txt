# Fetches a DOL from the test rig's host and runs it, see serve.py
enable_language(ASM)
find_package(fmt CONFIG REQUIRED)
find_package(libfat CONFIG REQUIRED)
find_package(libogc CONFIG REQUIRED)

add_executable(GCNetboot netboot.cpp stub.S)
target_link_libraries(GCNetboot PRIVATE
    libogc::bba libogc::libogc libfat::libfat fmt::fmt)
set_target_properties(GCNetboot PROPERTIES SUFFIX ".elf")

set(GC_NETBOOT_HOST "" CACHE STRING
    "address:port GCNetboot fetches from when sd:/netboot.txt is missing")
if(GC_NETBOOT_HOST)
  target_compile_definitions(GCNetboot PRIVATE
      GC_NETBOOT_HOST="${GC_NETBOOT_HOST}")
endif()
add_custom_command(
  TARGET GCNetboot
  POST_BUILD
  COMMAND "${ELF2DOL}" "$<TARGET_FILE:GCNetboot>" "$<TARGET_FILE:GCNetboot>.dol"
)
