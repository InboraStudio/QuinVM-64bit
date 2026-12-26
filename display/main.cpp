// main.cpp -- one Quin machine in a window. The engine runs on a thread of its own; the window ends when the machine does.
#include "../engine/control.h"
#include "../app/develop.h"
#include "../app/library.h"
#include "../machines/launch.h"
#include "../engine/pc.h"
#include "window.h"
#include <QApplication>
#include <QDir>
#include <QMessageBox>
#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QProcess>
#include <QPushButton>
#include <QScreen>
#include <QSettings>
#include <QStandardPaths>
#include <QThreadPool>
#ifdef _WIN32
#include <windows.h>
#endif

using namespace qv;

static void style(QMessageBox &b)
{
    const auto &c = kit::colors();
    b.setWindowTitle("QuinVM");
    b.setIcon(QMessageBox::NoIcon);
    b.setStyleSheet(QString("QMessageBox { background: %1; } QLabel { color: %2; }"
                    "QPushButton { background: %3; color: %2; border: 1px solid %4; border-radius: 7px; padding: 5px 12px; }"
                    "QPushButton:default { background: %5; color: %6; border-color: %7; } QPushButton:focus { outline: none; }")
                    .arg(c.window.name(), c.text.name(), c.card.name(), c.dark ? "#3a3a3f" : "#d8d8d8", c.button.name(), c.buttonText.name(), c.buttonLine.name()));
}

// Puts QuinVM among the PC's apps. GNOME needs that too: it only remembers "yes, this app may have my shortcuts" for apps it knows.
static void introduce()
{
#ifndef _WIN32                                          // there the installer does it
    QString dir = QStandardPaths::writableLocation(QStandardPaths::ApplicationsLocation), path = dir + "/quinvm.desktop";
    QString pictures = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + "/icons/hicolor/256x256/apps";
    if (dir.isEmpty()) return;
    QByteArray want = "[Desktop Entry]\nType=Application\nName=QuinVM\nComment=Runs Quin OS\nExec=\"" + QFile::encodeName(QCoreApplication::applicationFilePath()) +
                      "\"\nIcon=quinvm\nCategories=System;Emulator;\nStartupWMClass=quinvm\n";
    QFile f(path);
    if (f.open(QIODevice::ReadOnly) && f.readAll() == want) return;
    f.close();
    QDir().mkpath(dir);
    QDir().mkpath(pictures);
    QFile::remove(pictures + "/quinvm.png");
    QFile::copy(":/icons/quinvm.png", pictures + "/quinvm.png");
    QFile::setPermissions(pictures + "/quinvm.png", QFile::ReadOwner | QFile::WriteOwner | QFile::ReadGroup | QFile::ReadOther);
    if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) f.write(want);
#endif
}

static void name()
{
    QApplication::setApplicationName("QuinVM");
    QApplication::setOrganizationName("QuinVM");
    QApplication::setDesktopFileName("quinvm");
    QApplication::setWindowIcon(QIcon(":/icons/quinvm.png"));
    introduce();
}

int main(int argc, char **argv)
{
#ifdef _WIN32
    // It has windows and no terminal of its own. When quinvm.com started it, Ctrl+C there is meant for it too.
    if (GetEnvironmentVariableW(L"QUINVM_CONSOLE", nullptr, 0)) AttachConsole(ATTACH_PARENT_PROCESS);
#endif
    Options o;
    int r = parseOptions(argc, argv, o);
    if (r == -2) {
#ifndef _WIN32
        if (qEnvironmentVariableIsEmpty("DISPLAY") && qEnvironmentVariableIsEmpty("WAYLAND_DISPLAY") && qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) {
            char *help[] = {argv[0], const_cast<char *>("help"), nullptr};
            return parseOptions(2, help, o);
        }
#endif
        QApplication app(argc, argv);
        name();
        Library l;
        l.show();
        return QApplication::exec();
    }
    if (r == -3) {
        SavedMachine m;
        Store s;
        std::string err;
        if (!s.find(o.develop, m, err)) { fprintf(stderr, "%s\n", err.c_str()); return 1; }
        QApplication app(argc, argv);
        name();
        kit::followDesktop({});
        auto *w = new DevWindow(s, m);
        w->setAttribute(Qt::WA_DeleteOnClose);
        w->show();
        return QApplication::exec();
    }
    if (r != -1) return r;
    if (o.engine == SavedMachine::Engine::Auto) o.engine = engineProblem().empty() ? SavedMachine::Engine::Own : SavedMachine::Engine::Qemu;
    if (o.headless || (o.engine == SavedMachine::Engine::Qemu && !o.pcSize)) return runPlain(o);
    FILE *out = o.engine == SavedMachine::Engine::Qemu ? stdout : openLog(o);
    if (!out) return fail(o, o.log + " cannot be written");
    blockSignals();                                    // before Qt starts threads of its own
    QApplication::setAttribute(Qt::AA_ShareOpenGLContexts);        // the window shows pictures the graphics thread made
#ifndef _WIN32
    if (qEnvironmentVariableIsEmpty("QT_XCB_GL_INTEGRATION")) qputenv("QT_XCB_GL_INTEGRATION", "xcb_egl");       // GLX cannot share them
#endif
    QSurfaceFormat gl;
    gl.setRenderableType(QSurfaceFormat::OpenGL);
    QSurfaceFormat::setDefaultFormat(gl);
    QApplication app(argc, argv);
    name();
    kit::followDesktop({});
    static std::atomic<bool> ended{false};
    auto failed = [&o](const std::string &why) {
        if (!o.problem.empty()) return fail(o, why);   // the library says it
        ended = true;                                  // nothing runs any more: Ctrl+C and kill just close the message
        unblockSignals();
        QMessageBox b;
        style(b);
        b.setText("Quin could not run");
        b.setInformativeText(QString::fromStdString(why));
        b.addButton("Close", QMessageBox::AcceptRole);
        b.exec();
        return 1;
    };
    if (o.pcSize || (o.fullScreen && !o.screenGiven)) {    // one of Quin's pixels for each of the PC's
        QScreen *sc = QGuiApplication::primaryScreen();
        o.machine.width = static_cast<uint32_t>(sc->size().width() * sc->devicePixelRatio() + 0.5);
        o.machine.height = static_cast<uint32_t>(sc->size().height() * sc->devicePixelRatio() + 0.5);
        o.machine.forceScreen = o.pcSize && o.machine.width <= 4096 && o.machine.height <= 2160;
    }
    if (o.engine == SavedMachine::Engine::Qemu) return runPlain(o);
    GlShare gl3d;
    if (auto *share = QOpenGLContext::globalShareContext(); share && share->isValid() && !share->isOpenGLES() && share->format().version() >= qMakePair(3, 2))
#ifdef _WIN32
        if (auto *wgl = share->nativeInterface<QNativeInterface::QWGLContext>()) {
            QOffscreenSurface nowhere;                 // the only way to learn how its pixels are stored
            nowhere.setFormat(share->format());
            nowhere.create();
            if (share->makeCurrent(&nowhere)) { gl3d = {nullptr, wgl->nativeContext(), GetPixelFormat(wglGetCurrentDC())}; share->doneCurrent(); }
        }
#else
        if (auto *egl = share->nativeInterface<QNativeInterface::QEGLContext>()) gl3d = {egl->display(), egl->nativeContext(), 0};
#endif
    if (o.machine.gpu && !gl3d.context) {
        o.machine.gpu = false;
        fputs("[QuinVM] Quin draws with the processor: this desktop has no OpenGL that can be shared\n", out);
    }
    Machine vm(o.machine);
    vm.glShare = gl3d;
    bool saves = !o.machine.snapshots.empty();
    vm.onLog = [out, too = o.logToo](const char *s, size_t n) { writeLog(out, too, s, n); };
    onStopSignal([&vm] { if (ended) _exit(1); return vm.link.shutdown(false); }, [&vm] { vm.stop(); });
    std::string err;
    ControlServer control(vm, ControlServer::pathFor(o.machine.name));
    if (!control.start(err)) return failed(err);

    bool ok = true;
    {
        QuinWindow w(vm, o.matchWindow);
        w.setTitle(QString::fromStdString(o.title));
        QSize room = w.screen()->availableSize() * 4 / 5;
        w.resize(QSize(static_cast<int>(o.machine.width), static_cast<int>(o.machine.height)).scaled(room, Qt::KeepAspectRatio));
        QSettings kept;                                // where the window was left
        QString key = "window/" + QString::fromStdString(o.machine.name);
        if (QSize s = kept.value(key + "/size").toSize(); s.isValid() && o.matchWindow) w.resize(s.boundedTo(w.screen()->availableSize()));
        if (o.matchWindow) vm.link.setScreen(static_cast<uint32_t>(w.width() * w.devicePixelRatio() + 0.5), static_cast<uint32_t>(w.height() * w.devicePixelRatio() + 0.5));
        vm.onRefused = [&w](const std::string &why) {
            QMetaObject::invokeMethod(qApp, [&w, why] { w.say("Quin starts anew. " + QString::fromStdString(why), 8000); }, Qt::QueuedConnection);
        };
        std::thread saver;
        bool saving = false;
        bool asking = false, leaving = false, told = false;
        QTimer answers;
        w.mayClose = [&] {
            if (asking || saving) return false;
            asking = true;
            QMessageBox b;
            style(b);
            bool asks = vm.link.connected();           // it can be asked, and saves everything itself
            b.setText(leaving ? "Quin is still switching off" : "Switch Quin off?");
            b.setInformativeText(leaving ? "An app may be asking about unsaved work in Quin's window. Switching off now loses that work." :
                                 asks ? "Quin closes its apps and switches off. An app with unsaved work asks you first." :
                                        "Work that is not saved in Quin is lost. To keep it, use Shut Down inside Quin.");
            bool gentle = asks && !leaving;
            bool may = saves && !leaving && (!o.machine.gpu || vm.link.canResume());
            if (may) {
                b.setText("Close Quin?");
                b.setInformativeText("Save keeps Quin exactly as it is now, with its open apps, and goes on from there the next time.\n\n" +
                                     QString(asks ? "Switch off closes the apps. One with unsaved work asks you first." : "Switch off loses work that is not saved."));
            }
            auto *keep = b.addButton(leaving ? "Wait" : "Keep running", QMessageBox::RejectRole);
            auto *off = b.addButton(leaving ? "Switch off now" : "Switch off", gentle && !may ? QMessageBox::AcceptRole : QMessageBox::DestructiveRole);
            auto *save = may ? b.addButton("Save", QMessageBox::AcceptRole) : nullptr;
            b.setDefaultButton(save ? save : gentle ? off : keep);
            b.setEscapeButton(keep);
            b.winId();                                 // makes its window, so that it can belong to Quin's
            b.windowHandle()->setTransientParent(&w);
            b.setWindowModality(Qt::ApplicationModal);
            b.exec();
            asking = false;
            std::string e;
            if (b.clickedButton() == keep || !b.clickedButton()) return false;
            if (!o.preview.empty()) vm.screen.savePng(o.preview, e, 1120);
            if (save && b.clickedButton() == save) {
                saving = true;
                w.say("Saving", 60000);
                if (saver.joinable()) saver.join();
                saver = std::thread([&] {              // it takes a moment, and the window goes on being drawn
                    std::string why;
                    if (vm.suspend(why)) return;       // the machine has ended, and the window goes with it
                    QMetaObject::invokeMethod(&app, [&w, &saving, why] { saving = false; w.say("Not saved: " + QString::fromStdString(why), 6000); }, Qt::QueuedConnection);
                });
                return false;
            }
            if (gentle && vm.link.shutdown(false)) { leaving = true; w.say("Switching off", 4000); answers.start(200); }
            else vm.stop();
            return false;                              // the window goes when the machine has ended
        };
        answers.callOnTimeout(&w, [&] {
            std::string a = vm.link.answer();
            bool asks = a.rfind("asking ", 0) == 0;
            if (asks && !told) w.say(QString::fromStdString(a.substr(7)) + " may have unsaved work. Quin switches off when you have answered it", 6000);
            told = asks;
            if (a != "kept") return;
            answers.stop();
            leaving = false;
            w.say("Quin keeps running", 2500);
        });
        QProcess build;                                // builds Quin and restarts this machine, for whoever works on Quin
        QObject::connect(&build, &QProcess::finished, &w, [&](int code) {
            QStringList l = QString::fromUtf8(build.readAllStandardError()).split('\n', Qt::SkipEmptyParts);
            if (code) w.say((l.isEmpty() ? QString("The build failed") : l.last()) + ". Right Ctrl + F12 shows more", 6000);
            else w.say("Built. Quin restarts", 2000);
        });
        QStringList id{QString::fromStdString(o.machine.name)};
        if (saves) {                                   // it is one of the saved machines
            w.rebuild = [&] {
                if (build.state() != QProcess::NotRunning) { w.say("Quin is being built already", 2000); return; }
                w.say("Building Quin. It restarts when that went well", 4000);
                build.start(QString::fromStdString(selfPath()), QStringList("rebuild") + id + QStringList("--quiet"));
            };
            w.develop = [&] { QProcess::startDetached(QString::fromStdString(selfPath()), QStringList("develop") + id); };
        }
        if (o.fullScreen) w.showFullScreen(); else if (kept.value(key + "/max").toBool()) w.showMaximized(); else w.show();
        std::thread engine([&] {
            ok = vm.run();
            QMetaObject::invokeMethod(&app, [] { QApplication::exit(); }, Qt::QueuedConnection);
        });
        std::atomic<bool> end{false};
        std::thread preview;
        if (!o.preview.empty()) preview = std::thread([&] { keepPreview(vm, o.preview, end); });
        app.exec();
        if (!(w.windowStates() & Qt::WindowFullScreen)) {
            bool max = w.windowStates() & Qt::WindowMaximized;
            kept.setValue(key + "/max", max);
            if (!max) kept.setValue(key + "/size", w.size());
        }
        end = true;
        if (preview.joinable()) preview.join();
        QThreadPool::globalInstance()->waitForDone();
        vm.stop();                                     // the desktop session may have ended the app instead
        engine.join();
        if (saver.joinable()) saver.join();
    }
    return ok ? 0 : failed(vm.error());
}
