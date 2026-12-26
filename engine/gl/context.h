// context.h -- making OpenGL ready to use, which every system does in its own way: linux/gl.cpp, windows/gl.cpp.
#pragma once
#include "virgl.h"

namespace qv {

class GlContexts {
public:
    GlContexts();
    ~GlContexts();
    // On the thread that will use them. Without a window it finds a graphics card by itself. nullptr: done; otherwise why not.
    const char *open(const GlShare &share);
    void *make(int major, int minor);                  // all of them share their textures. nullptr: the driver cannot
    bool use(void *context);                           // nullptr: none
    void destroy(void *context);
private:
    struct Own;
    std::unique_ptr<Own> o_;
};

} // namespace qv
