// setup.h -- the page on which a machine is set up, and later changed.
#pragma once
#include "../machines/launch.h"
#include "kit.h"
#include <QScrollArea>

class SetupPage final : public QWidget {
public:
    // existing: change this one. Otherwise a new machine, with good values filled in.
    SetupPage(const qv::Store &store, const qv::SavedMachine *existing, bool canCancel);
    std::function<void()> cancelled;
    // from and source say where a new machine's disk comes from. start: run it right away.
    std::function<void(qv::SavedMachine, qv::Store::DiskFrom from, std::string source, bool start)> done;
    void complain(const QString &why);

private:
    struct DiskChoice { QString text, note; qv::Store::DiskFrom from; std::string source; };
    QWidget *card(const QString &title);
    QWidget *row(QWidget *card, const QString &name, const QString &note, QWidget *control);
    void fillLists();
    void pickDisk(int i);
    void showStorage();
    void finish(bool start);
    qv::SavedMachine m_;
    bool isNew_;
    std::vector<DiskChoice> disks_;
    int disk_ = 0;
    int size_;                                         // of a new disk, in GB
    QWidget *sizeRow_ = nullptr;
    std::string storage_, usual_;                      // where a new machine's own disk goes: chosen, and otherwise
    QVBoxLayout *cards_;
    QLineEdit *name_;
    QLabel *problem_, *diskNote_ = nullptr, *isoNote_ = nullptr, *storageNote_ = nullptr;
    kit::Select *diskSelect_ = nullptr;
    QVBoxLayout *ports_ = nullptr, *folders_ = nullptr;
};
