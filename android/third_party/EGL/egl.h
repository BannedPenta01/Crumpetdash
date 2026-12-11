/*
 * Minimal EGL headers for Android NDK API 29 compatibility.
 * Based on Khronos EGL 1.5 specification and Android NDK headers.
 */
#ifndef EGL_EGL_H
#define EGL_EGL_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stddef.h>
#include <stdint.h>

/* EGL Types */
typedef int32_t EGLint;
typedef unsigned int EGLBoolean;
typedef unsigned int EGLenum;
typedef void* EGLConfig;
typedef void* EGLContext;
typedef void* EGLDisplay;
typedef void* EGLSurface;
typedef void* EGLClientBuffer;
typedef void (*__eglMustCastToProperFunctionPointerType)(void);

typedef EGLenum EGlenum;

/* EGL Versioning */
#define EGL_VERSION_1_0           1
#define EGL_VERSION_1_1           1
#define EGL_VERSION_1_2           1
#define EGL_VERSION_1_3           1
#define EGL_VERSION_1_4           1
#define EGL_VERSION_1_5           1

/* EGL Constants */
#define EGL_FALSE                 0
#define EGL_TRUE                  1

/* EGL Constants for eglQuerySurface */
#define EGL_WIDTH                 0x3057
#define EGL_HEIGHT                0x3056

/* Errors */
#define EGL_SUCCESS               0x3000
#define EGL_NOT_INITIALIZED       0x3001
#define EGL_BAD_ACCESS            0x3002
#define EGL_BAD_ALLOC             0x3003
#define EGL_BAD_ATTRIBUTE         0x3004
#define EGL_BAD_CONFIG            0x3005
#define EGL_BAD_CONTEXT           0x3006
#define EGL_BAD_CURRENT_SURFACE   0x3007
#define EGL_BAD_DISPLAY           0x3008
#define EGL_BAD_MATCH             0x3009
#define EGL_BAD_NATIVE_PIXMAP     0x300A
#define EGL_BAD_NATIVE_WINDOW     0x300B
#define EGL_BAD_PARAMETER         0x300C
#define EGL_BAD_SURFACE           0x300D

/* Special handles */
#define EGL_NO_DISPLAY            ((EGLDisplay)0)
#define EGL_NO_SURFACE            ((EGLSurface)0)
#define EGL_NO_CONTEXT            ((EGLContext)0)
#define EGL_DEFAULT_DISPLAY       ((void*)0)

/* Config Attributes */
#define EGL_BUFFER_SIZE           0x3020
#define EGL_ALPHA_SIZE            0x3021
#define EGL_BLUE_SIZE             0x3022
#define EGL_GREEN_SIZE            0x3023
#define EGL_RED_SIZE              0x3024
#define EGL_DEPTH_SIZE            0x3025
#define EGL_STENCIL_SIZE          0x3026
#define EGL_CONFIG_CAVEAT         0x3027
#define EGL_CONFIG_ID             0x3028
#define EGL_LEVEL                 0x3029
#define EGL_MAX_PBUFFER_HEIGHT    0x302A
#define EGL_MAX_PBUFFER_PIXELS    0x302B
#define EGL_MAX_PBUFFER_WIDTH     0x302C
#define EGL_NATIVE_RENDERABLE     0x302D
#define EGL_NATIVE_VISUAL_ID      0x302E
#define EGL_NATIVE_VISUAL_TYPE    0x302F
#define EGL_SAMPLES               0x3031
#define EGL_SAMPLE_BUFFERS        0x3032
#define EGL_SURFACE_TYPE          0x3033
#define EGL_TRANSPARENT_TYPE      0x3034
#define EGL_TRANSPARENT_BLUE_VALUE 0x3035
#define EGL_TRANSPARENT_GREEN_VALUE 0x3036
#define EGL_TRANSPARENT_RED_VALUE 0x3037
#define EGL_BIND_TO_TEXTURE_RGB   0x3039
#define EGL_BIND_TO_TEXTURE_RGBA  0x303A
#define EGL_MIN_SWAP_INTERVAL     0x303B
#define EGL_MAX_SWAP_INTERVAL     0x303C
#define EGL_LUMINANCE_SIZE        0x303D
#define EGL_ALPHA_MASK_SIZE       0x303E
#define EGL_COLOR_BUFFER_TYPE     0x303F
#define EGL_RENDERABLE_TYPE       0x3040
#define EGL_MATCH_NATIVE_PIXMAP   0x3041
#define EGL_CONFORMANT            0x3042

#define EGL_SLOW_CONFIG           0x3050
#define EGL_NON_CONFORMANT_CONFIG 0x3051
#define EGL_TRANSPARENT_RGB       0x3052
#define EGL_RGB_BUFFER            0x308E
#define EGL_LUMINANCE_BUFFER      0x308F

/* Config Caveats */
#define EGL_DONT_CARE             ((EGLint) -1)

/* Surface Types */
#define EGL_PBUFFER_BIT           0x0001
#define EGL_PIXMAP_BIT            0x0002
#define EGL_WINDOW_BIT            0x0004
#define EGL_VG_COLORSPACE_LINEAR_BIT 0x0020
#define EGL_VG_ALPHA_FORMAT_PRE_BIT  0x0040
#define EGL_MULTISAMPLE_RESOLVE_BOX_BIT 0x0200
#define EGL_SWAP_BEHAVIOR_PRESERVED_BIT 0x0400

/* Renderable Types */
#define EGL_OPENGL_ES_BIT         0x0001
#define EGL_OPENVG_BIT            0x0002
#define EGL_OPENGL_ES2_BIT        0x0004
#define EGL_OPENGL_BIT            0x0008
#define EGL_OPENGL_ES3_BIT_KHR    0x0040

/* Transparency */
#define EGL_NONE                  0x3038
#define EGL_TRANSPARENT_RGB       0x3052

/* Context Attributes */
#define EGL_CONTEXT_CLIENT_VERSION 0x3098

/* EGL 1.5 */
#define EGL_CONTEXT_MAJOR_VERSION 0x3098
#define EGL_CONTEXT_MINOR_VERSION 0x30FB
#define EGL_CONTEXT_OPENGL_DEBUG  0x31B0
#define EGL_CONTEXT_OPENGL_FORWARD_COMPATIBLE 0x31B1
#define EGL_CONTEXT_OPENGL_ROBUST_ACCESS 0x31B2
#define EGL_OPENGL_ES3_BIT        0x0040

/* Function Prototypes */
EGLint eglGetError(void);
EGLDisplay eglGetDisplay(void* native_display);
EGLBoolean eglInitialize(EGLDisplay dpy, EGLint* major, EGLint* minor);
EGLBoolean eglTerminate(EGLDisplay dpy);
const char* eglQueryString(EGLDisplay dpy, EGLint name);
EGLBoolean eglGetConfigs(EGLDisplay dpy, EGLConfig* configs, EGLint config_size, EGLint* num_config);
EGLBoolean eglChooseConfig(EGLDisplay dpy, const EGLint* attrib_list, EGLConfig* configs, EGLint config_size, EGLint* num_config);
EGLBoolean eglGetConfigAttrib(EGLDisplay dpy, EGLConfig config, EGLint attribute, EGLint* value);

EGLSurface eglCreateWindowSurface(EGLDisplay dpy, EGLConfig config, void* native_window, const EGLint* attrib_list);
EGLSurface eglCreatePbufferSurface(EGLDisplay dpy, EGLConfig config, const EGLint* attrib_list);
EGLBoolean eglDestroySurface(EGLDisplay dpy, EGLSurface surface);

EGLContext eglCreateContext(EGLDisplay dpy, EGLConfig config, EGLContext share_context, const EGLint* attrib_list);
EGLBoolean eglDestroyContext(EGLDisplay dpy, EGLContext ctx);

EGLBoolean eglMakeCurrent(EGLDisplay dpy, EGLSurface draw, EGLSurface read, EGLContext ctx);
EGLContext eglGetCurrentContext(void);
EGLSurface eglGetCurrentSurface(EGLint readdraw);
EGLDisplay eglGetCurrentDisplay(void);

EGLBoolean eglSwapBuffers(EGLDisplay dpy, EGLSurface surface);
EGLBoolean eglSwapInterval(EGLDisplay dpy, EGLint interval);

EGLBoolean eglQuerySurface(EGLDisplay dpy, EGLSurface surface, EGLint attribute, EGLint* value);
EGLBoolean eglQueryContext(EGLDisplay dpy, EGLContext ctx, EGLint attribute, EGLint* value);

EGLBoolean eglWaitClient(void);
EGLBoolean eglWaitGL(void);
EGLBoolean eglWaitNative(EGLint engine);

EGLBoolean eglBindAPI(EGLenum api);
EGLenum eglQueryAPI(void);

EGLSurface eglCreatePbufferFromClientBuffer(EGLDisplay dpy, EGlenum buftype, EGLClientBuffer buffer, EGLConfig config, const EGLint* attrib_list);
EGLBoolean eglReleaseThread(void);

__eglMustCastToProperFunctionPointerType eglGetProcAddress(const char* procname);

/* Extensions */
#define EGL_KHR_image             1
#define EGL_KHR_image_base        1
#define EGL_KHR_gl_texture_2D_image 1
#define EGL_KHR_gl_texture_cubemap_image 1
#define EGL_KHR_gl_renderbuffer_image 1
#define EGL_KHR_create_context    1
#define EGL_KHR_surfaceless_context 1
#define EGL_KHR_wait_sync         1
#define EGL_KHR_partial_update    1
#define EGL_ANDROID_image_native_buffer 1
#define EGL_ANDROID_get_native_client_buffer 1
#define EGL_ANDROID_blob_cache    1
#define EGL_ANDROID_native_fence_sync 1
#define EGL_ANDROID_presentation_time 1
#define EGL_ANDROID_recordable    1

#ifdef __cplusplus
}
#endif

#endif /* EGL_EGL_H */
