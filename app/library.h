// library.h -- the window with every machine in it.
#pragma once
#include "../machines/launch.h"
#include "kit.h"
#include <QPointer>
#include <condition_variable>
#include <map>

struct Live { bool running = false, paused = false, qemu = false, linked = false; int w = 0, h = 0; long up = 0; };
struct Saves { bool away = false; std::vector<qv::Snapshot> all; };        // away: saved while it ran; newest first

class SetupPage;

class Library final : public kit::Window {
public:
    Library();
    ~Library() override;
    void newMachine();

private:
    void paintEvent(QPaintEvent *) override;
    void changeEvent(QEvent *e) override;
    void closeEvent(QCloseEvent *e) override;
    void keyPressEvent(QKeyEvent *e) override;

    void build();                                      // everything, also when light changes to dark
    void watch();                                      // on a thread of its own: asks the machines how they are
    void news(std::vector<qv::SavedMachine> all, std::map<std::string, Live> live, std::map<std::string, Saves> saves);
    void showSide();
    void showMachine();
    void tick();                                       // what changes all the time: how long it runs, its picture
    void setPage(QWidget *w);
    void edit(const qv::SavedMachine &m);
    void leaveSetup();
    const qv::SavedMachine *current() const;
    Live live(const std::string &id) const { auto i = live_.find(id); return i == live_.end() ? Live{} : i->second; }
    Saves saves(const std::string &id) const { auto i = saves_.find(id); return i == saves_.end() ? Saves{} : i->second; }
    Saves readSaves(const qv::SavedMachine &m) const;

    void start(const qv::SavedMachine &m, const std::vector<std::string> &extra = {}, bool sure = false);
    void switchOff(const qv::SavedMachine &m, bool again);         // again: and on, a restart
    void switchOffNow(const qv::SavedMachine &m, bool again, bool force);
    // Something short that needs the machine left alone: `doing` stands under its name until it is done.
    void busy(const qv::SavedMachine &m, const QString &doing, std::function<bool(std::string &)> job, const QString &failed);
    void save(const qv::SavedMachine &m);
    void startFresh(const qv::SavedMachine &m);
    void newSnapshot(const qv::SavedMachine &m);
    void backTo(const qv::SavedMachine &m, const qv::Snapshot &x);
    void forget(const qv::SavedMachine &m, const qv::Snapshot &x);
    QWidget *snapshotRow(const qv::SavedMachine &m, bool busy);
    void send(const std::string &id, const std::string &line);
    void copy(const qv::SavedMachine &m, bool asTemplate);
    void trash(const qv::SavedMachine &m);
    void moreMenu(QWidget *anchor, const qv::SavedMachine &m);
    void problem(const QString &title, const std::string &why, const qv::SavedMachine *offerQemu = nullptr);
    // Work that takes a while, off the window's thread. `then` runs on it again, unless the window is gone.
    void work(const QString &title, std::function<bool(const qv::Progress &, std::string &)> job, std::function<void(bool, std::string)> then);

    qv::Store store_;
    std::vector<qv::SavedMachine> all_;
    std::map<std::string, Live> live_;
    std::map<std::string, Saves> saves_;
    std::map<std::string, QString> busy_;              // "Starting", for machines something is being done with
    std::string at_;
    QString sideKey_, pageKey_;
    QWidget *side_ = nullptr, *list_ = nullptr, *page_ = nullptr;
    QVBoxLayout *right_ = nullptr;
    QHBoxLayout *sideFoot_ = nullptr;
    QPointer<QLabel> state_;
    QPointer<QWidget> preview_;
    QPointer<SetupPage> setup_;
    bool first_ = true;

    std::vector<std::thread> jobs_;
    std::atomic<bool> stopJobs_{false};
    std::thread watcher_;
    std::mutex m_;
    std::condition_variable wake_;
    bool quit_ = false, look_ = false;
    std::string pictureOf_;                            // whose picture is on the page, while someone looks at it
};
