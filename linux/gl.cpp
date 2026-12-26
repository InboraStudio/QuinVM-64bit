#include "../engine/gl/context.h"
#include <epoxy/egl.h>

namespace qv {

struct GlContexts::Own {
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLConfig config = EGL_NO_CONFIG_KHR;
    EGLContext group = EGL_NO_CONTEXT;                 // whose textures are shared
    bool terminate = false;
};

GlContexts::GlContexts() : o_(std::make_unique<Own>()) {}

GlContexts::~GlContexts()
{
    if (o_->display == EGL_NO_DISPLAY) return;
    use(nullptr);
    if (o_->terminate) eglTerminate(o_->display);
    eglReleaseThread();
}

const char *GlContexts::open(const GlShare &share)
{
    auto &g = *o_;
    EGLint n = 0;
    if (share.display) {
        g.display = share.display;
        g.group = share.context;
        EGLint id = 0;
        if (g.group && eglQueryContext(g.display, g.group, EGL_CONFIG_ID, &id) && id) {
            EGLint a[] = {EGL_CONFIG_ID, id, EGL_NONE};
            if (!eglChooseConfig(g.display, a, &g.config, 1, &n) || !n) g.config = EGL_NO_CONFIG_KHR;
        }
    } else {
        // No window: straight to the graphics card, without a desktop in between.
        EGLDeviceEXT dev[8];
        if (!epoxy_has_egl_extension(EGL_NO_DISPLAY, "EGL_EXT_device_enumeration") || !eglQueryDevicesEXT(8, dev, &n)) return "no graphics card with OpenGL was found";
        for (int i = 0; i < n && g.display == EGL_NO_DISPLAY; i++) {
            EGLDisplay d = eglGetPlatformDisplayEXT(EGL_PLATFORM_DEVICE_EXT, dev[i], nullptr);
            if (d != EGL_NO_DISPLAY && eglInitialize(d, nullptr, nullptr)) g.display = d;
        }
        if (g.display == EGL_NO_DISPLAY) return "no graphics card with OpenGL was found";
        g.terminate = true;
        EGLint a[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_NONE};
        if (!eglChooseConfig(g.display, a, &g.config, 1, &n) || !n) g.config = EGL_NO_CONFIG_KHR;
    }
    return eglBindAPI(EGL_OPENGL_API) ? nullptr : "this graphics driver has no desktop OpenGL";
}

void *GlContexts::make(int major, int minor)
{
    EGLint a[] = {EGL_CONTEXT_MAJOR_VERSION, major, EGL_CONTEXT_MINOR_VERSION, minor, EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE};
    EGLContext c = eglCreateContext(o_->display, o_->config, o_->group, a);
    if (c == EGL_NO_CONTEXT) return nullptr;
    if (!o_->group) o_->group = c;
    return c;
}

bool GlContexts::use(void *c) { return eglMakeCurrent(o_->display, EGL_NO_SURFACE, EGL_NO_SURFACE, c ? c : EGL_NO_CONTEXT); }
void GlContexts::destroy(void *c) { eglDestroyContext(o_->display, c); }

} // namespace qv
