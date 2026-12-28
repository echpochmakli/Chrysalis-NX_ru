// Chrysalis-NX renders exclusively with native deko3d (nxui) and never initializes
// SDL Video / OpenGL / EGL. devkitPro's static libSDL2.a still references these
// 21 EGL entry points from SDL_egl.o inside SDL_Init(); stubbing them avoids
// dragging ~18 MiB of dead Mesa Zink + NVK Vulkan driver code into QLaunch RAM!
extern "C" {

void* eglGetDisplay(void*) { return nullptr; }
unsigned int eglInitialize(void*, int*, int*) { return 0; }
unsigned int eglTerminate(void*) { return 0; }
void* eglGetProcAddress(const char*) { return nullptr; }
unsigned int eglChooseConfig(void*, const int*, void**, int, int*) { return 0; }
unsigned int eglGetConfigAttrib(void*, void*, int, int*) { return 0; }
void* eglCreateContext(void*, void*, void*, const int*) { return nullptr; }
unsigned int eglDestroyContext(void*, void*) { return 0; }
void* eglCreatePbufferSurface(void*, void*, const int*) { return nullptr; }
void* eglCreateWindowSurface(void*, void*, void*, const int*) { return nullptr; }
unsigned int eglDestroySurface(void*, void*) { return 0; }
unsigned int eglMakeCurrent(void*, void*, void*, void*) { return 0; }
unsigned int eglSwapBuffers(void*, void*) { return 0; }
unsigned int eglSwapInterval(void*, int) { return 0; }
unsigned int eglWaitNative(int) { return 0; }
unsigned int eglWaitGL(void) { return 0; }
unsigned int eglBindAPI(unsigned int) { return 0; }
unsigned int eglQueryAPI(void) { return 0; }
const char* eglQueryString(void*, int) { return nullptr; }
int eglGetError(void) { return 0x3001; } // EGL_NOT_INITIALIZED
void* eglGetPlatformDisplay(unsigned int, void*, const long*) { return nullptr; }

} // extern "C"
