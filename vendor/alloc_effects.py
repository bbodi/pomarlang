"""Which C functions a binding generator marks #alloc: one rule per library, each a name pattern plus
two explicit lists for what the pattern gets wrong. vendor/alloc_effects_test.py pins known cases.

Resource creation, resizing, loading and library-owned string/list results can allocate. Queries into
caller buffers, ordinary updates and resource release keep their nonallocating declarations. These are
foreign API contracts: the compiler cannot verify the implementation of a driver or shared library.
"""
import re

GL = re.compile(r'gl(?:Create|Gen(?!erate)|GenerateMipmap|Compile|Link|ShaderSource|ShaderBinary|ProgramBinary|BufferData|NamedBufferData|BufferStorage|NamedBufferStorage|TexImage|TextureStorage|TexStorage|CompressedTexImage|CopyTexImage|RenderbufferStorage|NamedRenderbufferStorage|MapBuffer|MapNamedBuffer|FenceSync|GetProgramBinary)')

def gl_may_allocate(name):
    """name: a GL command, glFoo."""
    return bool(GL.match(name))

SDL = re.compile(r'(?:Init|Create|Open|Load|Convert|Duplicate|CopySurface|ScaleSurface|RenderReadPixels|Capture|MapFile|Add|Insert|Register|PushEvent|SetClipboard|SetPrimarySelection|SetWindowTitle|SetHint|SetEnvironment|SetProperty|SetStringProperty|SetPointerProperty|SetError|Show|GetClipboardText|GetPrimarySelectionText|GetBasePath|GetPrefPath|GetCurrentDirectory|GetUserFolder|GetEnvironmentVariable|Get.*(?:Properties|Path|Storage|Devices|Displays|Modes)|GetGamepads|GetJoysticks|GetAudioPlaybackDevices|GetAudioRecordingDevices|GetCameras|GetSensors|GetMice|GetKeyboards|GetTouchDevices|Glob|Enumerate|malloc|calloc|realloc|strdup|strndup|iconv_string|asprintf|vasprintf|GL_CreateContext|GL_LoadLibrary|Vulkan_LoadLibrary)')

def sdl_may_allocate(name):
    """name: an SDL3 function, SDL_Foo."""
    return bool(SDL.match(name.removeprefix('SDL_')))

# raylib: loading, generating, encoding and the Image* functions that replace image.data. The *Alloc
# text functions return a buffer the caller frees; their plain twins write into one static buffer.
RAYLIB = re.compile(r'(?:Init|Load|Gen|Image|Export|Compress|Decompress|Encode|Decode|MemAlloc|MemRealloc|GetClipboard|SetWindowTitle|SetClipboardText|OpenURL|TakeScreenshot)|.*Alloc$')
# the pattern misses these: they replace wave.data, read and rewrite a file, or upload to the GPU
RAYLIB_EXTRA_ALLOC = {"WaveCopy", "WaveCrop", "WaveFormat", "FileTextReplace", "UploadMesh"}
# the pattern catches these: they draw into image.data in place, or only compute a value
RAYLIB_NON_ALLOC = {
    "LoadVrStereoConfig", "ImageAlphaClear", "ImageClearBackground",
    "ImageDrawPixel", "ImageDrawPixelV", "ImageDrawLine", "ImageDrawLineV", "ImageDrawLineEx",
    "ImageDrawTriangle", "ImageDrawTriangleLines", "ImageDrawTriangleFan", "ImageDrawTriangleStrip",
    "ImageDrawRectangle", "ImageDrawRectangleV", "ImageDrawRectangleRec", "ImageDrawRectangleLines",
    "ImageDrawCircle", "ImageDrawCircleV", "ImageDrawCircleLines", "ImageDrawCircleLinesV",
}

def raylib_may_allocate(name):
    """name: a raylib.h function. raymath's pure numerical functions do not match."""
    if name in RAYLIB_EXTRA_ALLOC: return True
    if name in RAYLIB_NON_ALLOC: return False
    return bool(RAYLIB.match(name))
