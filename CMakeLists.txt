cmake_minimum_required(VERSION 3.25)
project(xmusic360 C)

add_executable(xmusic360 src/main.c)
set_target_properties(xmusic360 PROPERTIES C_STANDARD 17 C_EXTENSIONS ON)
target_compile_options(xmusic360 PRIVATE -Wall -Wextra -Werror)

xsdk_add_shaders(xmusic360 src/ui.vert src/ui.frag)
xsdk_add_xex(xmusic360)
