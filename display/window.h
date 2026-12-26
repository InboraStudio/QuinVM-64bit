// window.h -- the window Quin is shown in: draws its screen, and passes the keyboard and mouse on to it.
#pragma once
#include "../engine/machine.h"
#include "grab.h"
#include <QOpenGLExtraFunctions>
#include <QOpenGLShaderProgram>
#include <QOpenGLWindow>
#include <QTimer>
#include <set>

class QuinWindow final : public QOpenGLWindow, protected QOpenGLExtraFunctions {
public:
    QuinWindow(qv::Machine &vm, bool match);           // match: Quin's screen is as big as the window
    ~QuinWindow() override;
    std::function<bool()> mayClose;                    // asked when the user closes the window
    std::function<void()> rebuild, develop;            // Right Ctrl + F5 and Right Ctrl + F12
    void say(const QString &text, int ms);             // a line at the top of the picture, for a moment

private:
    void initializeGL() override;
    void paintGL() override;
    void resizeEvent(QResizeEvent *e) override;
    bool event(QEvent *e) override;
    void keyPressEvent(QKeyEvent *e) override;
    void keyReleaseEvent(QKeyEvent *e) override;
    void mouseMoveEvent(QMouseEvent *e) override;
    void mousePressEvent(QMouseEvent *e) override;
    void mouseReleaseEvent(QMouseEvent *e) override;
    void mouseDoubleClickEvent(QMouseEvent *e) override { mousePressEvent(e); }
    void wheelEvent(QWheelEvent *e) override;
    void focusInEvent(QFocusEvent *e) override;
    void focusOutEvent(QFocusEvent *e) override;

    void news();                                       // Quin drew something or changed its pointer
    void showPointer(const qv::Cursor &c);
    bool exact(int w, int h) const;                    // is that the window's size in the PC's pixels
    QRectF picture() const;                            // where Quin's screen is inside the window
    void moveTo(QPointF p);
    void releaseAll();
    void giveShortcuts(bool toQuin);
    void key(int k, bool down, bool again);
    void toggleFullScreen();
    void paintNote();
    void tellSize();
    void sendClipboard();
    void gotClip(uint32_t kind, const std::string &data);
    bool dragged(QEvent *e);
    void showCopies();

    qv::Machine &vm_;
    std::atomic<bool> posted_{false};
    QTimer bootTimer_;                                 // the boot screen is plain memory: nobody says when it changes
    std::unique_ptr<QOpenGLShaderProgram> program_;
    GLuint texture_ = 0;
    int texW_ = 0, texH_ = 0;
    QSize guest_;
    uint64_t pointerSerial_ = ~0ull;
    double pointerScale_ = 0;
    std::set<int> keys_, buttons_;                     // held down right now
    int wheel_ = 0;
    std::unique_ptr<ShortcutGrab> grab_;
    bool toQuin_ = true;                               // where shortcuts go; Right Ctrl by itself changes it
    bool alone_ = false;                               // Right Ctrl is down and nothing else has happened since
    bool wasMaximized_ = false;
    bool match_;
    QTimer sizeTimer_, linkTimer_, clipTimer_;
    bool clipNew_ = true;                              // copied on this PC and not sent yet
    std::set<int> copies_;                             // files on their way into Quin
    QString note_;
    QTimer noteTimer_;
};
