// gl.cpp -- OpenGL on Windows needs a window for its pixels even when nobody will see any. This one is never shown.
#include <windows.h>
#include "../engine/gl/context.h"
#include <epoxy/gl.h>
#include <epoxy/wgl.h>

namespace qv {

struct GlContexts::Own {
    HWND window = nullptr;
    HDC dc = nullptr;
    HGLRC group = nullptr;
    PFNWGLCREATECONTEXTATTRIBSARBPROC create = nullptr;
};

GlContexts::GlContexts() : o_(std::make_unique<Own>()) {}

GlContexts::~GlContexts()
{
    if (!o_->dc) return;
    use(nullptr);
    ReleaseDC(o_->window, o_->dc);
    DestroyWindow(o_->window);
}

const char *GlContexts::open(const GlShare &share)
{
    auto &g = *o_;
    WNDCLASSW c{};
    c.style = CS_OWNDC;
    c.lpfnWndProc = DefWindowProcW;
    c.hInstance = GetModuleHandleW(nullptr);
    c.lpszClassName = L"QuinVM graphics";
    RegisterClassW(&c);
    g.window = CreateWindowExW(0, c.lpszClassName, L"", WS_POPUP | WS_CLIPCHILDREN | WS_CLIPSIBLINGS, 0, 0, 8, 8, nullptr, nullptr, c.hInstance, nullptr);
    if (!g.window || !(g.dc = GetDC(g.window))) return "Windows gave no place to draw";
    PIXELFORMATDESCRIPTOR p{};
    p.nSize = sizeof p;
    p.nVersion = 1;
    p.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    p.iPixelType = PFD_TYPE_RGBA;
    p.cColorBits = 32;
    p.cAlphaBits = 8;
    // The same format as the window's, because drivers share textures only between contexts that are alike.
    int format = share.format;
    if (format) DescribePixelFormat(g.dc, format, sizeof p, &p);
    if (!format || !SetPixelFormat(g.dc, format, &p)) {
        format = ChoosePixelFormat(g.dc, &p);
        if (!format || !SetPixelFormat(g.dc, format, &p)) return "no graphics card with OpenGL was found";
    }
    HGLRC old = wglCreateContext(g.dc);                // the way to a real one leads through an old one
    if (!old || !wglMakeCurrent(g.dc, old)) return "no graphics card with OpenGL was found";
    g.create = reinterpret_cast<PFNWGLCREATECONTEXTATTRIBSARBPROC>(reinterpret_cast<void *>(::wglGetProcAddress("wglCreateContextAttribsARB")));
    wglMakeCurrent(nullptr, nullptr);
    wglDeleteContext(old);
    g.group = static_cast<HGLRC>(share.context);
    return g.create ? nullptr : "the graphics driver is too old: OpenGL 3.3 is needed. The newest driver from the maker of the card usually helps";
}

void *GlContexts::make(int major, int minor)
{
    int a[] = {WGL_CONTEXT_MAJOR_VERSION_ARB, major, WGL_CONTEXT_MINOR_VERSION_ARB, minor, WGL_CONTEXT_PROFILE_MASK_ARB, WGL_CONTEXT_CORE_PROFILE_BIT_ARB, 0};
    HGLRC c = o_->create ? o_->create(o_->dc, o_->group, a) : nullptr;
    if (c && !o_->group) o_->group = c;
    return c;
}

bool GlContexts::use(void *c) { return wglMakeCurrent(c ? o_->dc : nullptr, static_cast<HGLRC>(c)); }
void GlContexts::destroy(void *c) { wglDeleteContext(static_cast<HGLRC>(c)); }

} // namespace qv
