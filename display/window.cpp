#include "window.h"
#include "../engine/keys.h"
#include <QBuffer>
#include <QClipboard>
#include <QDropEvent>
#include <QFileInfo>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QMimeData>
#include <QPainter>
#include <QPixmap>
#include <QScreen>
#include <QSettings>
#include <QThreadPool>

using namespace qv;

QuinWindow::QuinWindow(Machine &vm, bool match) : QOpenGLWindow(QOpenGLContext::globalShareContext()), vm_(vm), match_(match)
{
    setMinimumSize({480, 300});
    bootTimer_.setInterval(16);
    connect(&bootTimer_, &QTimer::timeout, this, [this] { news(); });
    bootTimer_.start();
    noteTimer_.setSingleShot(true);
    connect(&noteTimer_, &QTimer::timeout, this, [this] { note_.clear(); update(); });
    sizeTimer_.setSingleShot(true);
    connect(&sizeTimer_, &QTimer::timeout, this, [this] { tellSize(); });
    connect(this, &QWindow::screenChanged, this, [this] { sizeTimer_.start(200); });
    clipTimer_.setSingleShot(true);
    connect(&clipTimer_, &QTimer::timeout, this, [this] { sendClipboard(); });
    connect(QGuiApplication::clipboard(), &QClipboard::dataChanged, this, [this] { clipNew_ = true; clipTimer_.start(50); });
    linkTimer_.setInterval(300);                       // for what waits until Quin listens, and for the progress of copies
    connect(&linkTimer_, &QTimer::timeout, this, [this] { if (clipNew_) sendClipboard(); showCopies(); });
    linkTimer_.start();
    vm_.link.onClip = [this](uint32_t kind, std::string data) {
        QMetaObject::invokeMethod(this, [this, kind, data = std::move(data)] { gotClip(kind, data); }, Qt::QueuedConnection);
    };
    // From the machine's threads, any number of times: one pass of the event loop takes all of it.
    vm_.screen.changed = [this] {
        if (!posted_.exchange(true)) QMetaObject::invokeMethod(this, [this] { posted_ = false; news(); }, Qt::QueuedConnection);
    };
}

QuinWindow::~QuinWindow()                              // the machine has ended by now
{
    vm_.screen.changed = nullptr;
    vm_.link.onClip = nullptr;
    grab_.reset();
    if (!context()) return;
    makeCurrent();
    if (texture_) glDeleteTextures(1, &texture_);
    program_.reset();
    doneCurrent();
}

// Quin's sizes are even numbers: a window one pixel larger still shows each of its pixels as one of the PC's.
bool QuinWindow::exact(int w, int h) const
{
    double dx = width() * devicePixelRatio() - w, dy = height() * devicePixelRatio() - h;
    return dx > -1 && dx < 2 && dy > -1 && dy < 2;
}

QRectF QuinWindow::picture() const
{
    if (guest_.isEmpty()) return {{}, QSizeF(size())};
    if (exact(guest_.width(), guest_.height())) return {{}, QSizeF(guest_) / devicePixelRatio()};
    QSizeF s = QSizeF(guest_).scaled(QSizeF(size()), Qt::KeepAspectRatio);
    return {QPointF((width() - s.width()) / 2, (height() - s.height()) / 2), s};
}

void QuinWindow::news()
{
    bool draw = false;
    Cursor c;
    double scale = pointerScale_;
    {
        std::lock_guard g(vm_.screen.m);
        auto &s = vm_.screen;
        if (s.pixels || s.glShown) {
            guest_ = {s.width, s.height};
            draw = s.glShown ? s.glFresh : s.raw || !s.dirty.empty();
            scale = picture().width() * devicePixelRatio() / s.width;
        }
        if (s.raw != bootTimer_.isActive()) { if (s.raw) bootTimer_.start(); else bootTimer_.stop(); }
        if (s.cursor.serial != pointerSerial_ || scale != pointerScale_) c = s.cursor;
        else c.serial = pointerSerial_;
    }
    if (c.serial != pointerSerial_ || scale != pointerScale_) { pointerScale_ = scale; showPointer(c); }
    if (draw) update();
}

// Quin's pointer becomes the window's own: the PC moves it, so it never lags behind the hand.
void QuinWindow::showPointer(const Cursor &c)
{
    pointerSerial_ = c.serial;
    if (c.argb.size() != 64 * 64 || pointerScale_ <= 0) { setCursor(Qt::BlankCursor); return; }
    QImage img(reinterpret_cast<const uchar *>(c.argb.data()), 64, 64, QImage::Format_ARGB32);
    int px = std::clamp(static_cast<int>(64 * pointerScale_ + 0.5), 16, 256);
    QPixmap p = QPixmap::fromImage(img.convertToFormat(QImage::Format_ARGB32_Premultiplied).scaled(px, px, Qt::KeepAspectRatio, Qt::SmoothTransformation));
    p.setDevicePixelRatio(devicePixelRatio());
    double k = px / 64.0 / devicePixelRatio();
    setCursor(QCursor(p, static_cast<int>(c.hotX * k + 0.5), static_cast<int>(c.hotY * k + 0.5)));
}

// ── drawing ─────────────────────────────────────────────────────────────────

void QuinWindow::initializeGL()
{
    initializeOpenGLFunctions();
    program_ = std::make_unique<QOpenGLShaderProgram>();
    program_->addShaderFromSourceCode(QOpenGLShader::Vertex,
        "attribute vec2 at; uniform vec2 size, part; varying vec2 uv;\n"
        "void main() { uv = vec2(at.x, 1.0 - at.y) * part; gl_Position = vec4((at * 2.0 - 1.0) * size, 0.0, 1.0); }");
    // Quin's own pixels are blue first in memory; uploaded as red first and swapped here, which every driver can do.
    program_->addShaderFromSourceCode(QOpenGLShader::Fragment,
        "uniform sampler2D tex; uniform bool card; varying vec2 uv;\n"
        "void main() { vec3 c = texture2D(tex, uv).rgb; gl_FragColor = vec4(card ? c : c.bgr, 1.0); }");
    program_->bindAttributeLocation("at", 0);
    if (!program_->link()) qWarning("The picture cannot be drawn: %s", qPrintable(program_->log()));
    glGenTextures(1, &texture_);
    texW_ = texH_ = 0;
}

void QuinWindow::paintGL()
{
    double dpr = devicePixelRatio();
    int w = static_cast<int>(width() * dpr + 0.5), h = static_cast<int>(height() * dpr + 0.5);
    GlPicture *card = nullptr;                         // a picture that is on the graphics card already
    glBindTexture(GL_TEXTURE_2D, texture_);
    {
        std::lock_guard g(vm_.screen.m);
        auto &s = vm_.screen;
        if (s.pixels && (s.width != texW_ || s.height != texH_)) {
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, s.width, s.height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            texW_ = s.width;
            texH_ = s.height;
            s.dirty = {0, 0, texW_, texH_};
        }
        Rect d = s.raw ? Rect{0, 0, texW_, texH_} : s.dirty;
        if (s.pixels && !d.empty()) {
            glPixelStorei(0x0CF2 /* GL_UNPACK_ROW_LENGTH */, s.width);
            glTexSubImage2D(GL_TEXTURE_2D, 0, d.x, d.y, d.w, d.h, GL_RGBA, GL_UNSIGNED_BYTE,
                            s.pixels + static_cast<size_t>(d.y) * static_cast<size_t>(s.width) + d.x);
            glPixelStorei(0x0CF2, 0);
        }
        s.dirty = {};
        if (s.glShown) {
            if (s.glFresh) { std::swap(s.glFront, s.glReady); s.glFresh = false; }
            if (s.gl[s.glFront].w) card = &s.gl[s.glFront];     // the graphics thread leaves this one alone from here on
        }
    }
    if (card && card->drawn) glWaitSync(static_cast<GLsync>(card->drawn), 0, GL_TIMEOUT_IGNORED);
    int picW = card ? card->w : texW_, picH = card ? card->h : texH_;
    glViewport(0, 0, w, h);
    glDisable(GL_BLEND);                               // the note's painter leaves its own settings behind
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, card ? card->texture : texture_);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    if (!picW) return;
    // Sharp when one of Quin's pixels is one of the PC's, smooth at any other size. A pixel that is left over repeats the edge.
    bool sharp = exact(picW, picH);
    QSizeF pic = sharp ? QSizeF(w, h) : QSizeF(picW, picH).scaled(QSizeF(w, h), Qt::KeepAspectRatio);
    GLint filter = sharp ? GL_NEAREST : GL_LINEAR;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    static const GLfloat corners[] = {0, 0, 1, 0, 0, 1, 1, 1};
    program_->bind();
    program_->setUniformValue("tex", 0);
    program_->setUniformValue("card", card != nullptr);
    program_->setUniformValue("size", static_cast<float>(pic.width() / w), static_cast<float>(pic.height() / h));
    program_->setUniformValue("part", sharp ? static_cast<float>(w) / static_cast<float>(picW) : 1.0f, sharp ? static_cast<float>(h) / static_cast<float>(picH) : 1.0f);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, corners);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisableVertexAttribArray(0);
    program_->release();
    if (card) {
        if (card->released) glDeleteSync(static_cast<GLsync>(card->released));
        card->released = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        glFlush();
    }
    if (!note_.isEmpty()) paintNote();
}

void QuinWindow::paintNote()
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    QFont f = p.font();
    f.setPixelSize(13);
    p.setFont(f);
    QSizeF t = QFontMetricsF(f).size(Qt::TextSingleLine, note_);
    QRectF box((width() - t.width() - 28) / 2, 14, t.width() + 28, t.height() + 14);
    p.setPen(QPen(QColor(255, 255, 255, 40), 1));
    p.setBrush(QColor(26, 26, 26, 235));
    p.drawRoundedRect(box, 9, 9);
    p.setPen(Qt::white);
    p.drawText(box, Qt::AlignCenter, note_);
}

void QuinWindow::say(const QString &text, int ms)
{
    note_ = text;
    noteTimer_.start(ms);
    update();
}

void QuinWindow::resizeEvent(QResizeEvent *e)
{
    QOpenGLWindow::resizeEvent(e);
    news();                                            // the pointer is scaled with the picture
    sizeTimer_.start(200);                             // Quin follows when the dragging stops
}

void QuinWindow::tellSize()
{
    if (!match_ || !isVisible() || windowStates() & Qt::WindowMinimized) return;
    double dpr = devicePixelRatio();
    vm_.link.setScreen(static_cast<uint32_t>(width() * dpr + 0.5), static_cast<uint32_t>(height() * dpr + 0.5));
}

// ── clipboard and files ─────────────────────────────────────────────────────

// What was copied on this PC goes to Quin while its window is the active one: a desktop does not show it to others anyway.
void QuinWindow::sendClipboard()
{
    if (!clipNew_ || !vm_.link.clipboard() || !vm_.link.connected() || !isActive()) return;
    clipNew_ = false;
    QClipboard *c = QGuiApplication::clipboard();
    if (c->ownsClipboard()) return;                    // it came from Quin
    const QMimeData *m = c->mimeData();
    if (!m || m->hasFormat("x-kde-passwordManagerHint")) return;       // a password manager's copy stays on this PC
    if (m->hasUrls() && !m->urls().isEmpty() && m->urls().first().isLocalFile()) return;       // files are dragged over
    if (m->hasText() && !m->text().isEmpty()) { vm_.link.sendClip(Link::Text, m->text().toStdString()); return; }
    if (!m->hasImage()) return;
    auto img = qvariant_cast<QImage>(m->imageData());
    if (img.isNull()) return;
    QThreadPool::globalInstance()->start([this, img] {               // the pool is done before the machine goes (main.cpp)
        QByteArray png;
        QBuffer b(&png);
        b.open(QIODevice::WriteOnly);
        if (img.save(&b, "PNG")) vm_.link.sendClip(Link::Png, png.toStdString());
    });
}

void QuinWindow::gotClip(uint32_t kind, const std::string &data)
{
    auto *m = new QMimeData;
    if (kind == Link::Text) m->setText(QString::fromStdString(data));
    else {
        QImage img = QImage::fromData(QByteArray::fromStdString(data), "PNG");
        if (img.isNull()) { delete m; return; }
        m->setData("image/png", QByteArray::fromStdString(data));
        m->setImageData(img);
    }
    QGuiApplication::clipboard()->setMimeData(m);
}

// Files let go over the window land where they are let go: on Quin's desktop, in the folder a window shows, or in Downloads.
bool QuinWindow::dragged(QEvent *e)
{
    if (e->type() == QEvent::DragLeave) return true;
    auto *d = static_cast<QDropEvent *>(e);
    std::vector<std::string> paths;
    for (auto &u : d->mimeData()->urls()) if (u.isLocalFile()) paths.push_back(u.toLocalFile().toStdString());
    if (paths.empty() || !vm_.link.connected()) {
        d->ignore();
        if (e->type() == QEvent::DragEnter && !paths.empty()) say("This Quin is too old to take files", 2500);
        return true;
    }
    d->setDropAction(Qt::CopyAction);
    d->accept();
    if (e->type() != QEvent::Drop) return true;
    QRectF r = picture();
    auto part = [](double v) { return static_cast<int>(std::clamp(v, 0.0, 1.0) * 65535); };
    std::string err;
    int id = vm_.link.put(paths, part((d->position().x() - r.x()) / r.width()), part((d->position().y() - r.y()) / r.height()), "", err);
    if (id) copies_.insert(id); else say(QString::fromStdString(err), 4000);
    return true;
}

void QuinWindow::showCopies()
{
    uint64_t n = 0, all = 0;
    for (auto i = copies_.begin(); i != copies_.end();) {
        Link::Progress p;
        if (vm_.link.progress(*i, p) && !p.done) { n += p.bytes; all += p.total; ++i; continue; }
        if (!p.error.empty()) say("Not copied: " + QString::fromStdString(p.error), 5000);
        else if (note_.startsWith("Copying to Quin")) say("Copied", 1200);
        i = copies_.erase(i);
    }
    if (all) say(QString("Copying to Quin, %1%").arg(n * 100 / all), 1500);
}

// ── keyboard and mouse ──────────────────────────────────────────────────────

bool QuinWindow::event(QEvent *e)
{
    if (e->type() == QEvent::Close && mayClose && !mayClose()) { e->ignore(); return true; }
    if (e->type() == QEvent::DragEnter || e->type() == QEvent::DragMove || e->type() == QEvent::DragLeave || e->type() == QEvent::Drop) return dragged(e);
    if (e->type() == QEvent::Hide && grab_) grab_->windowGone();
    if (e->type() == QEvent::PlatformSurface && grab_ &&
        static_cast<QPlatformSurfaceEvent *>(e)->surfaceEventType() == QPlatformSurfaceEvent::SurfaceAboutToBeDestroyed) grab_->windowGone();
    return QOpenGLWindow::event(e);
}

constexpr int kRightCtrl = 97, kF5 = 63, kF11 = 87, kF12 = 88;

// Which key it is, not which letter: Quin has its own keyboard layouts. X11 and Wayland number keys as Linux does, plus 8.
static int linuxKey(const QKeyEvent *e)
{
#ifdef _WIN32
    return keyByScancode(e->nativeScanCode());
#else
    return static_cast<int>(e->nativeScanCode()) - 8;
#endif
}

void QuinWindow::keyPressEvent(QKeyEvent *e) { key(linuxKey(e), true, e->isAutoRepeat()); }
void QuinWindow::keyReleaseEvent(QKeyEvent *e) { key(linuxKey(e), false, e->isAutoRepeat()); }

void QuinWindow::key(int k, bool down, bool again)
{
    if (k <= 0) return;
    if (!down) {
        if (again || !keys_.erase(k)) return;
        vm_.key(k, false);
        if (k == kRightCtrl && alone_) giveShortcuts(!toQuin_);
        return;
    }
    if (k == kRightCtrl) { if (!again) alone_ = true; }
    else {
        alone_ = false;
        if ((k == kF5 || k == kF12) && keys_.count(kRightCtrl)) { auto &f = k == kF5 ? rebuild : develop; if (f && !again) f(); return; }
        if (k == kF11 && keys_.count(kRightCtrl)) { if (!again) toggleFullScreen(); return; }
    }
    keys_.insert(k);
    vm_.key(k, true);                                  // repeats too: a real keyboard sends them
}

void QuinWindow::giveShortcuts(bool toQuin)
{
    toQuin_ = toQuin;
    if (!grab_) { say("This desktop does not let QuinVM take its shortcuts", 3000); return; }
    grab_->set(toQuin);
    say(toQuin ? "Shortcuts go to Quin" : "Shortcuts go to this PC. Press Right Ctrl to give them back to Quin", toQuin ? 1500 : 3000);
}

void QuinWindow::toggleFullScreen()
{
    if (windowStates() & Qt::WindowFullScreen) { if (wasMaximized_) showMaximized(); else showNormal(); return; }
    wasMaximized_ = windowStates() & Qt::WindowMaximized;
    showFullScreen();
    say("Right Ctrl + F11 leaves full screen", 2500);
}

void QuinWindow::focusInEvent(QFocusEvent *e)
{
    QOpenGLWindow::focusInEvent(e);
    clipTimer_.start(50);
    if (!grab_ && (grab_ = ShortcutGrab::create(this))) {
        grab_->key = [this](int k, bool down, bool again) { key(k, down, again); };
        grab_->answered = [this](bool yes) {
            if (!toQuin_) return;
            if (!yes) { say("This PC keeps its own shortcuts. Press Right Ctrl twice to ask again", 4000); return; }
            QSettings s;
            if (s.value("shortcutHintShown").toBool()) return;
            s.setValue("shortcutHintShown", true);
            say("Every shortcut goes to Quin. Right Ctrl gives them back to this PC, Right Ctrl + F11 is full screen", 7000);
        };
    }
    if (grab_ && toQuin_) grab_->set(true);
}

void QuinWindow::moveTo(QPointF p)
{
    QRectF r = picture();
    vm_.pointer((p.x() - r.x()) / r.width(), (p.y() - r.y()) / r.height());
}

static int buttonCode(Qt::MouseButton b)
{
    switch (b) {
    case Qt::LeftButton: return Tablet::Left;
    case Qt::RightButton: return Tablet::Right;
    case Qt::MiddleButton: return Tablet::Middle;
    case Qt::BackButton: return Tablet::Side;
    case Qt::ForwardButton: return Tablet::Extra;
    default: return 0;
    }
}

void QuinWindow::mouseMoveEvent(QMouseEvent *e) { moveTo(e->position()); }

void QuinWindow::mousePressEvent(QMouseEvent *e)
{
    moveTo(e->position());
    alone_ = false;
    if (int b = buttonCode(e->button())) { buttons_.insert(b); vm_.button(b, true); }
}

void QuinWindow::mouseReleaseEvent(QMouseEvent *e)
{
    moveTo(e->position());
    if (int b = buttonCode(e->button()); b && buttons_.erase(b)) vm_.button(b, false);
}

void QuinWindow::wheelEvent(QWheelEvent *e)
{
    wheel_ += e->angleDelta().y();                     // touchpads send small parts of a step
    int steps = wheel_ / 120;
    wheel_ -= steps * 120;
    if (steps) vm_.wheel(steps);
}

// A key let go outside the window would stay down in Quin for ever.
void QuinWindow::focusOutEvent(QFocusEvent *e) { releaseAll(); QOpenGLWindow::focusOutEvent(e); }

void QuinWindow::releaseAll()
{
    for (int k : keys_) vm_.key(k, false);
    for (int b : buttons_) vm_.button(b, false);
    keys_.clear();
    buttons_.clear();
    alone_ = false;
}
