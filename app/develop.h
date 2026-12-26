// develop.h -- the window for whoever works on Quin: its log, graphs of what the machine does, and building it anew.
#pragma once
#include "../machines/develop.h"
#include "kit.h"
#include <QPointer>
#include <QProcess>
#include <QStackedLayout>
#include <QTimer>
#include <condition_variable>
#include <mutex>
#include <thread>

class LogView;
class Graph;

class DevWindow final : public kit::Window {
public:
    DevWindow(const qv::Store &store, const qv::SavedMachine &m);
    ~DevWindow() override;

private:
    void keyPressEvent(QKeyEvent *e) override;
    void watch();                                      // on a thread of its own: asks the machine once a second
    void news(bool on, bool building, const std::string &problem, const qv::Rates &r);
    void build();
    void gdb();
    void openPage(int i);

    qv::Store store_;
    qv::SavedMachine m_;
    bool on_ = false, building_ = false, dark_ = kit::colors().dark;
    QLabel *state_, *graphNote_, *buildNote_;
    kit::Segments *tabs_;
    kit::Button *buildButton_, *gdbButton_;
    QStackedLayout *pages_;
    LogView *log_, *buildLog_;
    QLineEdit *filter_;
    std::vector<Graph *> graphs_;
    QPointer<QProcess> building1_;                     // the build this window started
    std::thread watcher_;
    std::mutex lock_;
    std::condition_variable wake_;
    bool quit_ = false;
};
