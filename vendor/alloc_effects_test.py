"""Pins the #alloc rules of alloc_effects.py: run by test/vendor_gen.sh. Prints the wrong ones and exits 1."""
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from alloc_effects import gl_may_allocate, sdl_may_allocate, raylib_may_allocate

CASES = [
    (gl_may_allocate, True, ["glCreateProgram", "glGenTextures", "glBufferData", "glTexImage2D", "glLinkProgram", "glFenceSync"]),
    (gl_may_allocate, False, ["glClear", "glDrawArrays", "glUniform1f", "glDeleteTextures", "glGetError", "glBindBuffer"]),
    (sdl_may_allocate, True, ["SDL_CreateWindow", "SDL_Init", "SDL_GetBasePath", "SDL_GetGamepads", "SDL_malloc", "SDL_LoadBMP"]),
    (sdl_may_allocate, False, ["SDL_DestroyWindow", "SDL_PollEvent", "SDL_GetTicks", "SDL_Quit", "SDL_free", "SDL_GetError"]),
    (raylib_may_allocate, True, ["LoadTexture", "GenImageColor", "ImageResize", "ImageCopy", "TextReplaceAlloc", "TextInsertAlloc",
                                 "MemAlloc", "WaveCopy", "WaveCrop", "WaveFormat", "UploadMesh", "LoadDirectoryFilesEx"]),
    (raylib_may_allocate, False, ["DrawText", "TextCopy", "TextReplace", "TextInsert", "TextJoin", "TextSplit", "TextFormat",
                                  "ImageDrawPixel", "ImageDrawRectangle", "ImageClearBackground", "UnloadTexture", "Vector2Add",
                                  "LoadVrStereoConfig", "MemFree"]),
]
wrong = [f"{rule.__name__}({name}) is not {want}" for rule, want, names in CASES for name in names if rule(name) != want]
for line in wrong: print(line)
sys.exit(1 if wrong else 0)
