// Real Linux ELF/EGL/OpenGL headless probe. Only NVIDIA PCI + actual Vulkan/EGL
// UUID correlation can select a device; no default display or software fallback.
#define EGL_NO_X11 1
#define GL_GLEXT_PROTOTYPES 1
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/glcorearb.h>
#include <vulkan/vulkan.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { WIDTH=8, HEIGHT=8, BYTES=4*WIDTH*HEIGHT, MAX_DEVICES=256 };
static const GLuint64 timeout_ns=UINT64_C(5000000000);
#define FAIL_VK(expr) do { VkResult r_=(expr); if (r_!=VK_SUCCESS) { \
    fprintf(stderr,"glprobe: %s: VkResult %d\n",#expr,(int)r_); goto cleanup; } } while (0)
#define FAIL_EGL(expr) do { if (!(expr)) { \
    fprintf(stderr,"glprobe: %s: EGL error %#x\n",#expr,(unsigned)eglGetError()); goto cleanup; } } while (0)

static int has_extension(const char *list,const char *name) {
    if (!list || !name || !*name || strchr(name,' ')) return 0;
    size_t n=strlen(name);
    for (const char *p=list; (p=strstr(p,name)); p+=n)
        if ((p==list || p[-1]==' ') && (p[n]==' ' || p[n]=='\0')) return 1;
    return 0;
}

// Use the same exact discrete GPU/driver identity requirement as vkprobe.
// An all-zero UUID or multiple matching GPUs are not an unambiguous identity.
static int gpu_uuid(uint8_t uuid[VK_UUID_SIZE]) {
    int ok=0, matches=0;
    VkInstance inst=VK_NULL_HANDLE;
    VkPhysicalDevice *devices=NULL;
    uint32_t version=VK_API_VERSION_1_0;
    PFN_vkEnumerateInstanceVersion ver=(PFN_vkEnumerateInstanceVersion)vkGetInstanceProcAddr(VK_NULL_HANDLE,"vkEnumerateInstanceVersion");
    if (!ver) { fputs("glprobe: no Vulkan version query for PCI identity\n",stderr); goto cleanup; }
    FAIL_VK(ver(&version));
    if (version<VK_API_VERSION_1_2) { fputs("glprobe: Vulkan loader below 1.2; cannot establish GPU identity\n",stderr); goto cleanup; }
    VkApplicationInfo app={.sType=VK_STRUCTURE_TYPE_APPLICATION_INFO,.pApplicationName="Nekotia glprobe",.apiVersion=VK_API_VERSION_1_2};
    VkInstanceCreateInfo ci={.sType=VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,.pApplicationInfo=&app};
    FAIL_VK(vkCreateInstance(&ci,NULL,&inst));
    uint32_t count=0;
    FAIL_VK(vkEnumeratePhysicalDevices(inst,&count,NULL));
    if (!count || count>MAX_DEVICES) { fputs("glprobe: no or invalid physical device inventory\n",stderr); goto cleanup; }
    devices=calloc(count,sizeof(*devices));
    if (!devices) goto cleanup;
    FAIL_VK(vkEnumeratePhysicalDevices(inst,&count,devices));
    for (uint32_t i=0;i<count;++i) {
        VkPhysicalDeviceProperties basic;
        vkGetPhysicalDeviceProperties(devices[i],&basic);
        if (basic.vendorID!=0x10de || basic.deviceID!=0x2504 ||
            basic.deviceType!=VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU || basic.apiVersion<VK_API_VERSION_1_2) continue;
        VkPhysicalDeviceIDProperties id={.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceDriverProperties driver={.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES,.pNext=&id};
        VkPhysicalDeviceProperties2 properties={.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,.pNext=&driver};
        vkGetPhysicalDeviceProperties2(devices[i],&properties);
        if (driver.driverID!=VK_DRIVER_ID_NVIDIA_PROPRIETARY) continue;
        const uint8_t zero[VK_UUID_SIZE]={0};
        if (!memcmp(id.deviceUUID,zero,VK_UUID_SIZE)) { fputs("glprobe: GPU reports no usable UUID\n",stderr); goto cleanup; }
        ++matches;
        memcpy(uuid,id.deviceUUID,VK_UUID_SIZE);
        printf("glprobe: Vulkan identity %s 10de:2504 (NVIDIA proprietary)\n",basic.deviceName);
    }
    if (matches!=1) { fprintf(stderr,"glprobe: expected one matching NVIDIA GPU, found %d\n",matches); goto cleanup; }
    ok=1;
cleanup:
    free(devices);
    if (inst) vkDestroyInstance(inst,NULL);
    return ok;
}

static int gl_ok(const char *stage) {
    GLenum e=glGetError();
    if (e==GL_NO_ERROR) return 1;
    fprintf(stderr,"glprobe: %s: GL error %#x\n",stage,(unsigned)e); return 0;
}

static GLuint shader(GLenum kind,const char *src) {
    GLuint s=glCreateShader(kind);
    if (!s) { gl_ok("glCreateShader"); return 0; }
    glShaderSource(s,1,&src,NULL); glCompileShader(s);
    GLint status=0; glGetShaderiv(s,GL_COMPILE_STATUS,&status);
    if (!status) {
        char log[512]={0};
        glGetShaderInfoLog(s,sizeof(log),NULL,log);
        fprintf(stderr,"glprobe: GLSL compile failed: %.511s\n",log);
        glDeleteShader(s); return 0;
    }
    if (!gl_ok("GLSL compile")) { glDeleteShader(s); return 0; }
    return s;
}

static int finish_readback(uint8_t pixels[BYTES]) {
    GLsync sync=glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE,0);
    if (!sync) { gl_ok("glFenceSync"); return 0; }
    GLenum result=glClientWaitSync(sync,GL_SYNC_FLUSH_COMMANDS_BIT,timeout_ns);
    if (result!=GL_ALREADY_SIGNALED && result!=GL_CONDITION_SATISFIED) {
        fprintf(stderr,"glprobe: glClientWaitSync returned %#x; stopping rather than tearing down a pending GPU queue\n",(unsigned)result);
        fflush(NULL); _Exit(4);
    }
    glDeleteSync(sync);
    memset(pixels,0x5a,BYTES);
    glPixelStorei(GL_PACK_ALIGNMENT,1);
    glReadPixels(0,0,WIDTH,HEIGHT,GL_RGBA,GL_UNSIGNED_BYTE,pixels);
    return gl_ok("glReadPixels RGBA8");
}

static int validate_pixels(const uint8_t pixels[BYTES],int triangle) {
    const uint8_t red[4]={255,0,0,255}, green[4]={0,255,0,255}, blue[4]={0,0,255,255};
    unsigned inside=0,outside=0;
    for (unsigned y=0;y<HEIGHT;++y) for (unsigned x=0;x<WIDTH;++x) {
        unsigned X=2*x+1,Y=2*y+1;
        // glReadPixels and GL viewport both use bottom-left origin; all sample
        // centres avoid the triangle edges at (1,1), (7,1), (4,7).
        int covered=Y>2 && Y<14 && 2*X>Y+2 && 2*X<30-Y;
        const uint8_t *want=!triangle ? red : covered ? green : blue;
        const uint8_t *pixel=pixels+4*(y*WIDTH+x);
        if (memcmp(pixel,want,4)) {
            fprintf(stderr,"glprobe: pixel %u,%u: %u %u %u %u (expected %s)\n",
                    x,y,pixel[0],pixel[1],pixel[2],pixel[3],!triangle?"red":covered?"green":"blue");
            return 0;
        }
        if (covered) ++inside; else ++outside;
    }
    if (triangle && (inside!=18 || outside!=46)) return 0;
    return 1;
}

static int draw(void) {
    int ok=0;
    GLuint vs=0,fs=0,program=0,vao=0;
    GLint major=0,minor=0,samples=0,drawbuf=0,rgba[4]={0};
    glGetIntegerv(GL_MAJOR_VERSION,&major); glGetIntegerv(GL_MINOR_VERSION,&minor);
    glGetIntegerv(GL_SAMPLES,&samples);
    glGetIntegerv(GL_DRAW_BUFFER,&drawbuf);
    GLenum attachment;
    if (drawbuf==GL_BACK || drawbuf==GL_BACK_LEFT) attachment=GL_BACK_LEFT;
    else if (drawbuf==GL_FRONT || drawbuf==GL_FRONT_LEFT) attachment=GL_FRONT_LEFT;
    else { fputs("glprobe: ambiguous pbuffer draw buffer\n",stderr);return 0; }
    glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER,attachment,GL_FRAMEBUFFER_ATTACHMENT_RED_SIZE,&rgba[0]);
    glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER,attachment,GL_FRAMEBUFFER_ATTACHMENT_GREEN_SIZE,&rgba[1]);
    glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER,attachment,GL_FRAMEBUFFER_ATTACHMENT_BLUE_SIZE,&rgba[2]);
    glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER,attachment,GL_FRAMEBUFFER_ATTACHMENT_ALPHA_SIZE,&rgba[3]);
    if (!gl_ok("context/pbuffer format") || major<3 || (major==3 && minor<3) ||
        samples!=0 || rgba[0]!=8 || rgba[1]!=8 || rgba[2]!=8 || rgba[3]!=8) {
        fprintf(stderr,"glprobe: need GL3.3+, single-sample RGBA8 pbuffer (got %d.%d samples=%d rgba=%d,%d,%d,%d)\n",
                major,minor,samples,rgba[0],rgba[1],rgba[2],rgba[3]); return 0;
    }
    glViewport(0,0,WIDTH,HEIGHT);
    glDisable(GL_DITHER); glDisable(GL_BLEND); glDisable(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST); glDisable(GL_DEPTH_TEST); glDisable(GL_STENCIL_TEST);
    glDisable(GL_MULTISAMPLE); glDisable(GL_FRAMEBUFFER_SRGB);
    glColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);
    glReadBuffer((GLenum)drawbuf);
    glClearColor(1,0,0,1); glClear(GL_COLOR_BUFFER_BIT);
    uint8_t pixels[BYTES];
    if (!gl_ok("red clear") || !finish_readback(pixels) || !validate_pixels(pixels,0)) return 0;
    puts("glprobe: GPU clear/fence/readback verified (64 red RGBA8 pixels)");
    static const char vertex[]=
        "#version 330 core\n"
        "const vec2 points[3]=vec2[3](vec2(-0.75,-0.75),vec2(0.75,-0.75),vec2(0.0,0.75));\n"
        "void main(){ gl_Position=vec4(points[gl_VertexID],0.0,1.0); }\n";
    static const char fragment[]=
        "#version 330 core\n"
        "layout(location=0) out vec4 pixel; void main(){ pixel=vec4(0.0,1.0,0.0,1.0); }\n";
    vs=shader(GL_VERTEX_SHADER,vertex); fs=shader(GL_FRAGMENT_SHADER,fragment);
    if (!vs || !fs) goto cleanup;
    program=glCreateProgram();
    if (!program) { gl_ok("glCreateProgram"); goto cleanup; }
    glAttachShader(program,vs);glAttachShader(program,fs);glLinkProgram(program);
    GLint linked=0;glGetProgramiv(program,GL_LINK_STATUS,&linked);
    if (!linked) {
        char log[512]={0};glGetProgramInfoLog(program,sizeof(log),NULL,log);
        fprintf(stderr,"glprobe: GLSL program link failed: %.511s\n",log);goto cleanup;
    }
    glGenVertexArrays(1,&vao);
    if (!vao) { gl_ok("glGenVertexArrays"); goto cleanup; }
    glBindVertexArray(vao);glUseProgram(program);
    if (!gl_ok("shader pipeline")) goto cleanup;
    puts("glprobe: actual GL vertex+fragment shaders compiled and linked");
    glClearColor(0,0,1,1);glClear(GL_COLOR_BUFFER_BIT);
    glDrawArrays(GL_TRIANGLES,0,3);
    if (!gl_ok("glDrawArrays") || !finish_readback(pixels) || !validate_pixels(pixels,1)) goto cleanup;
    puts("glprobe: GPU triangle rasterization/fence/readback verified (18 green interior, 46 blue background RGBA8 pixels)");
    ok=1;
cleanup:
    glUseProgram(0); glBindVertexArray(0);
    if (vao) glDeleteVertexArrays(1,&vao);
    if (program) glDeleteProgram(program);
    if (fs) glDeleteShader(fs);
    if (vs) glDeleteShader(vs);
    return ok;
}

int main(int argc,char **argv) {
    (void)argv;
    if (argc!=1) { fputs("usage: glprobe\n",stderr);return 2; }
    setvbuf(stdout,NULL,_IONBF,0);
    puts("glprobe: reached main");
    uint8_t uuid[VK_UUID_SIZE];
    if (!gpu_uuid(uuid)) return 1;
    int ok=0,initialized=0,current=0;
    EGLDisplay display=EGL_NO_DISPLAY;
    EGLContext context=EGL_NO_CONTEXT;
    EGLSurface surface=EGL_NO_SURFACE;
    EGLDeviceEXT *devices=NULL,selected=NULL;
    EGLint major=0,minor=0,count=0;
    const char *client=eglQueryString(EGL_NO_DISPLAY,EGL_EXTENSIONS);
    if (!has_extension(client,"EGL_EXT_device_enumeration") && !has_extension(client,"EGL_EXT_device_base")) {
        fprintf(stderr,"glprobe: EGL device enumeration unavailable (error %#x)\n",(unsigned)eglGetError());goto cleanup;
    }
    if (!has_extension(client,"EGL_EXT_platform_device") ||
        (!has_extension(client,"EGL_EXT_device_query") && !has_extension(client,"EGL_EXT_device_base"))) {
        fputs("glprobe: EGL_EXT_platform_device/device_query missing\n",stderr);goto cleanup;
    }
    PFNEGLQUERYDEVICESEXTPROC query=(PFNEGLQUERYDEVICESEXTPROC)eglGetProcAddress("eglQueryDevicesEXT");
    PFNEGLQUERYDEVICESTRINGEXTPROC query_string=(PFNEGLQUERYDEVICESTRINGEXTPROC)eglGetProcAddress("eglQueryDeviceStringEXT");
    PFNEGLQUERYDEVICEBINARYEXTPROC query_binary=(PFNEGLQUERYDEVICEBINARYEXTPROC)eglGetProcAddress("eglQueryDeviceBinaryEXT");
    PFNEGLGETPLATFORMDISPLAYEXTPROC platform=(PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    if (!query || !query_string || !query_binary || !platform) { fputs("glprobe: missing EGL device/UUID entry point\n",stderr);goto cleanup; }
    FAIL_EGL(query(0,NULL,&count));
    if (count<=0 || count>MAX_DEVICES) { fputs("glprobe: invalid or empty EGL device inventory\n",stderr);goto cleanup; }
    EGLint allocated=count;
    devices=calloc((size_t)count,sizeof(*devices));
    if (!devices) goto cleanup;
    FAIL_EGL(query(allocated,devices,&count));
    if (count<0 || count>allocated) { fputs("glprobe: changed EGL device inventory\n",stderr);goto cleanup; }
    for (EGLint i=0;i<count;++i) {
        if (!has_extension(query_string(devices[i],EGL_EXTENSIONS),"EGL_EXT_device_persistent_id")) continue;
        uint8_t other[VK_UUID_SIZE];EGLint bytes=0;
        if (!query_binary(devices[i],EGL_DEVICE_UUID_EXT,sizeof(other),other,&bytes)) {
            fprintf(stderr,"glprobe: EGL UUID query: error %#x\n",(unsigned)eglGetError());goto cleanup;
        }
        if (bytes==(EGLint)sizeof(other) && !memcmp(uuid,other,sizeof(other))) {
            if (selected) { fputs("glprobe: ambiguous EGL handles for target UUID\n",stderr);goto cleanup; }
            selected=devices[i];
        }
    }
    if (!selected) { fputs("glprobe: no EGL device with the proven NVIDIA Vulkan UUID; refusing any fallback\n",stderr);goto cleanup; }
    puts("glprobe: EGL device UUID matches actual 10de:2504 Vulkan device");
    display=platform(EGL_PLATFORM_DEVICE_EXT,selected,NULL);
    FAIL_EGL(display!=EGL_NO_DISPLAY);
    FAIL_EGL(eglInitialize(display,&major,&minor));initialized=1;
    const char *vendor=eglQueryString(display,EGL_VENDOR);
    if (!vendor || (strcmp(vendor,"NVIDIA") && strcmp(vendor,"NVIDIA Corporation"))) {
        fputs("glprobe: matched device did not expose NVIDIA EGL vendor\n",stderr);goto cleanup;
    }
    printf("glprobe: EGL %d.%d vendor %s\n",major,minor,vendor);
    if ((major<1 || (major==1 && minor<5)) && !has_extension(eglQueryString(display,EGL_EXTENSIONS),"EGL_KHR_create_context")) {
        fputs("glprobe: EGL context-version selection unavailable\n",stderr);goto cleanup;
    }
    FAIL_EGL(eglBindAPI(EGL_OPENGL_API));
    const EGLint cfgattrs[]={EGL_SURFACE_TYPE,EGL_PBUFFER_BIT,EGL_RENDERABLE_TYPE,EGL_OPENGL_BIT,
        EGL_RED_SIZE,8,EGL_GREEN_SIZE,8,EGL_BLUE_SIZE,8,EGL_ALPHA_SIZE,8,EGL_SAMPLE_BUFFERS,0,
        EGL_SAMPLES,0,EGL_NONE};
    EGLConfig cfgs[MAX_DEVICES];EGLint n=0;
    FAIL_EGL(eglChooseConfig(display,cfgattrs,cfgs,MAX_DEVICES,&n));
    EGLConfig chosen=NULL;
    if (n<0 || n>MAX_DEVICES) goto cleanup;
    for (EGLint i=0;i<n;++i) {
        const EGLint keys[]={EGL_RED_SIZE,EGL_GREEN_SIZE,EGL_BLUE_SIZE,EGL_ALPHA_SIZE,EGL_SAMPLE_BUFFERS,EGL_SAMPLES};
        EGLint values[6];
        for (unsigned k=0;k<6;++k) FAIL_EGL(eglGetConfigAttrib(display,cfgs[i],keys[k],&values[k]));
        if (values[0]==8 && values[1]==8 && values[2]==8 && values[3]==8 && !values[4] && !values[5]) { chosen=cfgs[i];break; }
    }
    if (!chosen) { fputs("glprobe: no exact single-sample RGBA8 pbuffer config\n",stderr);goto cleanup; }
    const EGLint pbuf[]={EGL_WIDTH,WIDTH,EGL_HEIGHT,HEIGHT,EGL_NONE};
    surface=eglCreatePbufferSurface(display,chosen,pbuf);
    FAIL_EGL(surface!=EGL_NO_SURFACE);
    const EGLint ctx[]={EGL_CONTEXT_MAJOR_VERSION,3,EGL_CONTEXT_MINOR_VERSION,3,
        EGL_CONTEXT_OPENGL_PROFILE_MASK,EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,EGL_NONE};
    context=eglCreateContext(display,chosen,EGL_NO_CONTEXT,ctx);
    FAIL_EGL(context!=EGL_NO_CONTEXT);
    FAIL_EGL(eglMakeCurrent(display,surface,surface,context));current=1;
    const char *glvendor=(const char*)glGetString(GL_VENDOR);
    const char *renderer=(const char*)glGetString(GL_RENDERER);
    const char *version=(const char*)glGetString(GL_VERSION);
    if (!glvendor || strcmp(glvendor,"NVIDIA Corporation") || !renderer || !version ||
        strstr(renderer,"llvmpipe") || strstr(renderer,"softpipe") || strstr(renderer,"Software Rasterizer")) {
        fputs("glprobe: not genuine NVIDIA OpenGL context\n",stderr);goto cleanup;
    }
    printf("glprobe: GL_VENDOR=%s GL_RENDERER=%s GL_VERSION=%s\n",glvendor,renderer,version);
    ok=draw();
cleanup:
    if (current) eglMakeCurrent(display,EGL_NO_SURFACE,EGL_NO_SURFACE,EGL_NO_CONTEXT);
    if (context!=EGL_NO_CONTEXT) eglDestroyContext(display,context);
    if (surface!=EGL_NO_SURFACE) eglDestroySurface(display,surface);
    if (initialized) eglTerminate(display);
    free(devices);
    return ok ? 0 : 1;
}
