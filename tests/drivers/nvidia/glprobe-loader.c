// Only the open Debian GLVND 1.6.0 EGL dispatch library in an isolated guest.
// No vendor, EGL device selection, context, rendering or GPU API claim.
#define EGL_NO_X11 1
#include <EGL/egl.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int empty_directory(const char *path) {
    DIR *dir=opendir(path);
    if (!dir) { fprintf(stderr,"eglprobe: opendir %s: errno %d\n",path,errno); return 0; }
    struct dirent *entry;
    int clean=1;
    errno=0;
    while ((entry=readdir(dir))) {
        if (strcmp(entry->d_name,".") && strcmp(entry->d_name,"..")) { clean=0; break; }
        errno=0;
    }
    if (errno) { fprintf(stderr,"eglprobe: readdir %s: errno %d\n",path,errno); clean=0; }
    if (closedir(dir)) clean=0;
    if (!clean) fprintf(stderr,"eglprobe: expected empty vendor directory: %s\n",path);
    return clean;
}

int main(int argc,char **argv) {
    if (argc!=2 || strcmp(argv[1],"--loader-only")) {
        fputs("usage: eglprobe --loader-only (isolated no-vendor guest)\n",stderr);
        return 2;
    }
    setvbuf(stdout,NULL,_IONBF,0);
    puts("eglprobe: reached main");
    if (getenv("__EGL_VENDOR_LIBRARY_FILENAMES") || getenv("__EGL_VENDOR_LIBRARY_DIRS") ||
        getenv("EGL_PLATFORM") || getenv("LD_PRELOAD") || getenv("LD_LIBRARY_PATH")) {
        fputs("eglprobe: unexpected loader override; refusing test\n",stderr);
        return 1;
    }
    if (!empty_directory("/etc/glvnd/egl_vendor.d") ||
        !empty_directory("/usr/share/glvnd/egl_vendor.d")) return 1;

    // These exact results are implementation-specific to pinned libglvnd
    // v1.6.0 src/EGL/libegl.c; not generic EGL promises without a vendor.
    if (eglGetError()!=EGL_SUCCESS) return 1;
    const char *version=eglQueryString(EGL_NO_DISPLAY,EGL_VERSION);
    EGLint error=eglGetError();
    if (!version || strcmp(version,"1.5 libglvnd") || error!=EGL_SUCCESS) {
        fprintf(stderr,"eglprobe: unexpected client version (error %#x)\n",(unsigned)error);
        return 1;
    }
    const char *extensions=eglQueryString(EGL_NO_DISPLAY,EGL_EXTENSIONS);
    error=eglGetError();
    if (!extensions || extensions[0] || error!=EGL_SUCCESS) {
        fprintf(stderr,"eglprobe: expected empty client extensions (error %#x)\n",(unsigned)error);
        return 1;
    }
    // No client device extension is advertised. Do not call one.
    // Resolve and exercise the actual core dispatch entry point.
    PFNEGLGETDISPLAYPROC get_display=(PFNEGLGETDISPLAYPROC)eglGetProcAddress("eglGetDisplay");
    error=eglGetError();
    if (!get_display || error!=EGL_SUCCESS) {
        fprintf(stderr,"eglprobe: core eglGetDisplay dispatch absent (error %#x)\n",(unsigned)error);
        return 1;
    }
    EGLDisplay display=get_display(EGL_DEFAULT_DISPLAY);
    error=eglGetError();
    EGLint cleared=eglGetError();
    if (display!=EGL_NO_DISPLAY || error!=EGL_BAD_PARAMETER || cleared!=EGL_SUCCESS) {
        fprintf(stderr,"eglprobe: expected no vendor display (error %#x, next %#x)\n",
                (unsigned)error,(unsigned)cleared);
        return 1;
    }
    EGLDisplay current_display=eglGetCurrentDisplay();
    EGLContext current_context=eglGetCurrentContext();
    error=eglGetError();
    if (current_display!=EGL_NO_DISPLAY || current_context!=EGL_NO_CONTEXT || error!=EGL_SUCCESS) {
        fprintf(stderr,"eglprobe: unexpected current EGL state (error %#x)\n",(unsigned)error);
        return 1;
    }
    puts("eglprobe: OSS loader-only passed: 1.5 libglvnd; empty extensions; no vendor display (EGL_BAD_PARAMETER), error reset");
    return 0;
}
