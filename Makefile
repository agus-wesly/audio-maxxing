RAYLIB_INCLUDE_PATH = /opt/raylib-6.0/include
RAYLIB_LIB_PATH = /opt/raylib-6.0/lib
SDL3_LIB_PATH = /usr/local/lib

CFLAGS = -I$(RAYLIB_INCLUDE_PATH) -L$(RAYLIB_LIB_PATH) -Wl,-rpath,$(RAYLIB_LIB_PATH) -Wl,-rpath,$(SDL3_LIB_PATH) -Wall 

main: main.c
	clang-18 $(CFLAGS) main.c -lm -lSDL3 -l:libraylib.so -o main
