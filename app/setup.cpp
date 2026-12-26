#include "setup.h"
#include "../engine/disk/fresh.h"
#include "../engine/pc.h"
#include "../machines/qemu.h"
#include <QFileDialog>
#include <QFileInfo>
#include <QGuiApplication>
#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QPainter>
#include <QScreen>
#include <QScrollBar>

using namespace qv;
using namespace kit;

namespace {

QString gb(uint64_t b) { return b < 1000000 ? QString("less than 1 MB") : b < 100000000 ? QString("%1 MB").arg(b / 1000000) : QString("%1 GB").arg(b / 1e9, 0, 'f', 1); }

// The card's own name, asked once. Empty: no OpenGL here.
QString cardName()
{
    static const QString name = [] {
        QSurfaceFormat f;
        f.setRenderableType(QSurfaceFormat::OpenGL);
        QOpenGLContext c;
        c.setFormat(f);
        QOffscreenSurface s;
        s.setFormat(f);
        s.create();
        if (!c.create() || !c.makeCurrent(&s)) return QString();
        QString n = reinterpret_cast<const char *>(c.functions()->glGetString(0x1F01 /* GL_RENDERER */));
        c.doneCurrent();
        if (n.contains("llvmpipe")) return QString();
        n = n.section('/', 0, 0).section(" (", 0, 0);
        return n.remove("NVIDIA ").remove("Mesa Intel(R) ").trimmed();
    }();
    return name;
}

QSize pcScreen()
{
    QScreen *s = QGuiApplication::primaryScreen();
    return {static_cast<int>(s->size().width() * s->devicePixelRatio() + 0.5), static_cast<int>(s->size().height() * s->devicePixelRatio() + 0.5)};
}

class Card final : public QWidget {
public:
    using QWidget::QWidget;
    std::vector<QWidget *> rows;
private:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(QPen(colors().line, 1));
        p.setBrush(colors().card);
        p.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 10, 10);
        for (size_t i = 1; i < rows.size(); i++) p.fillRect(14, rows[i]->y(), width() - 28, 1, colors().line);
    }
};

void clear(QLayout *l)
{
    while (QLayoutItem *i = l->takeAt(0)) {
        if (i->widget()) { i->widget()->hide(); i->widget()->setParent(nullptr); i->widget()->deleteLater(); }
        if (i->layout()) clear(i->layout());
        delete i;
    }
}

QString shortPath(const std::string &p);

// How big a disk is, how big it can get, and what is free where it is.
QString roomOf(const std::string &disk)
{
    std::string err;
    auto d = qv::Disk::open(disk, false, err);
    if (!d) return "";
    QString s = "Takes " + gb(diskUse(disk)) + " now";
    if (d->size() >> 30) s += QString(" and can grow to %1 GB").arg(d->size() >> 30);
    return s + ". " + gb(freeSpace(disk)) + " is free there.";
}

QString shortPath(const std::string &p)
{
    QString s = QString::fromStdString(p), home = QDir::homePath();
    return s.startsWith(home + "/") ? "~" + s.mid(home.size()) : s;
}

} // namespace

SetupPage::SetupPage(const Store &store, const SavedMachine *existing, bool canCancel) : isNew_(!existing), size_(static_cast<int>(kUsualDisk))
{
    FoundQuin found = findQuin();
    if (existing) m_ = *existing;
    else {
        m_.config = startConfig();
        m_.config.iso = found.iso;
        m_.config.forwards = {{store.freePort(8081), 80}};
        m_.name = store.freeName("Quin");
        disks_.push_back({"A new disk", "All of Quin from the disc above, with nothing of anyone on it. It takes 2 GB and grows.", Store::DiskFrom::Fresh, ""});
        if (!found.disk.empty()) {
            disks_.push_back({"The Quin disk on this PC", (found.disk.rfind(dataFolder(), 0) == 0 || found.disk.rfind(placeFolder(), 0) == 0) ? shortPath(found.disk) + ". " + roomOf(found.disk) : "The same files as with QEMU. Only one of them can use it at a time.", Store::DiskFrom::Path, found.disk});
            disks_.push_back({"A copy of it", "Takes " + gb(diskUse(found.disk)) + " of the " + gb(freeSpace(store.folder(""))) + " that is free. The original stays as it is.", Store::DiskFrom::Copy, found.disk});
        }
        for (auto &t : store.list())
            if (t.isTemplate) disks_.push_back({"Template: " + QString::fromStdString(t.name), "Ready at once. Only what changes takes room.", Store::DiskFrom::Template, t.id});
    }
    MachineConfig &c = m_.config;

    auto *all = new QVBoxLayout(this);
    all->setContentsMargins(0, 0, 0, 0);
    all->setSpacing(0);
    auto *scroll = new QScrollArea;
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->viewport()->setAutoFillBackground(false);
    scroll->setFocusPolicy(Qt::NoFocus);
    scroll->verticalScrollBar()->setStyleSheet(QString("QScrollBar { background: transparent; width: 10px; margin: 0; } QScrollBar::handle { background: %1; border-radius: 3px; margin: 2px; min-height: 40px; }"
        "QScrollBar::add-line, QScrollBar::sub-line, QScrollBar::add-page, QScrollBar::sub-page { background: none; height: 0; }").arg(colors().dark ? "#46464c" : "#c9c9cd"));
    auto *inside = new QWidget;
    inside->setAutoFillBackground(false);
    auto *centre = new QHBoxLayout(inside);
    centre->setContentsMargins(28, 4, 28, 24);
    auto *column = new QWidget;
    column->setMaximumWidth(640);
    cards_ = new QVBoxLayout(column);
    cards_->setContentsMargins(0, 0, 0, 0);
    cards_->setSpacing(0);
    centre->addWidget(column);
    cards_->addWidget(label(isNew_ ? "Set up a machine" : "Settings of " + QString::fromStdString(m_.name), 20, false, QFont::DemiBold));
    cards_->addSpacing(4);

    if (std::string kvm = engineProblem(); !kvm.empty()) {
        auto *w = card("");
        QString more = QString::fromStdString(kvm) + (c.kernel.empty() && qemuInstalled() ? " Until then Quin runs with QEMU, much slower." : "");
        auto *l = label(more, 13);
        l->setWordWrap(true);
        l->setTextInteractionFlags(Qt::TextSelectableByMouse);
        auto *r = new QWidget;
        auto *h = new QHBoxLayout(r);
        h->setContentsMargins(14, 11, 14, 11);
        h->setSpacing(10);
        auto *i = new QLabel;
        i->setPixmap(glyph("warning", 18, colors().text, devicePixelRatio()));
        h->addWidget(i, 0, Qt::AlignTop);
        h->addWidget(l, 1);
        static_cast<Card *>(w)->rows.push_back(r);
        w->layout()->addWidget(r);
    }

    QWidget *w = card("");
    name_ = field(QString::fromStdString(m_.name), "Name", 260);
    name_->setMaxLength(60);
    row(w, "Name", "", name_);
    if (c.kernel.empty()) {
        auto *choose = new Button("Choose…");
        row(w, "Quin version", " ", choose);
        isoNote_ = w->findChildren<QLabel *>("note").last();
        auto show = [this] {
            std::string v = quinVersion(m_.config.iso);
            isoNote_->setText(m_.config.iso.empty() ? "Choose the file quin.iso" : (v.empty() ? "" : QString::fromStdString(v) + ", ") + shortPath(m_.config.iso));
        };
        show();
        connect(choose, &QAbstractButton::clicked, this, [this, show] {
            QString f = QFileDialog::getOpenFileName(window(), "Choose a Quin disc", m_.config.iso.empty() ? QDir::homePath() : QFileInfo(QString::fromStdString(m_.config.iso)).path(), "Quin disc (*.iso);;All files (*)");
            if (f.isEmpty()) return;
            std::string err;
            if (!isQuinDisc(f.toStdString(), err)) { complain(QString::fromStdString(err)); return; }
            complain("");
            m_.config.iso = f.toStdString();
            show();
            if (!isNew_) complain("This machine now starts this Quin. Its programs are still those on its disk. For all of the new version, make a new machine with a new disk.");
        });
    }
    if (isNew_) {
        QStringList names;
        for (auto &d : disks_) names << d.text;
        names << "Another disk file…";
        diskSelect_ = new Select(names, 0, "Disk");
        row(w, "Disk", " ", diskSelect_);
        diskNote_ = w->findChildren<QLabel *>("note").last();
        diskSelect_->changed = [this](int i) { pickDisk(i); };
        pickDisk(0);
        auto *box = new QWidget;
        auto *sh = new QHBoxLayout(box);
        sh->setContentsMargins(0, 0, 0, 0);
        sh->setSpacing(12);
        auto *slide = new Slider(8, static_cast<int>(kLargestDisk), 8, size_, "Disk size");
        auto *says = label(QString("%1 GB").arg(size_), 13);
        says->setFixedWidth(52);
        says->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        sh->addWidget(slide);
        sh->addWidget(says);
        sizeRow_ = row(w, "Disk size", "The most Quin can store. It takes that room only as it fills up", box);
        connect(slide, &QAbstractSlider::valueChanged, this, [this, says](int n) { size_ = n; says->setText(QString("%1 GB").arg(n)); });
        usual_ = store.folder("");
        while (usual_.size() > 1 && usual_.back() == '/') usual_.pop_back();
        auto *where = new Button("Choose…");
        row(w, "Storage", " ", where);
        storageNote_ = w->findChildren<QLabel *>("note").last();
        showStorage();
        connect(where, &QAbstractButton::clicked, this, [this] {
            QString d = QFileDialog::getExistingDirectory(window(), "Choose where this machine keeps its disk", QString::fromStdString(storage_.empty() ? usual_ : storage_));
            if (!d.isEmpty()) { storage_ = d.toStdString(); showStorage(); }
        });
    } else {
        row(w, "Disk", (m_.ownDisk ? "Its own, " : "") + (m_.ownDisk ? shortPath(c.disk) : shortPath(c.disk)) + ". " + roomOf(c.disk), nullptr);
    }

    w = card("Power");
    auto valued = [](Slider *s, std::function<QString(int)> text) {
        auto *box = new QWidget;
        auto *h = new QHBoxLayout(box);
        h->setContentsMargins(0, 0, 0, 0);
        h->setSpacing(12);
        auto *v = label(text(s->value()), 13);
        v->setFixedWidth(46);
        v->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        h->addWidget(s);
        h->addWidget(v);
        connect(s, &QAbstractSlider::valueChanged, v, [v, text](int n) { v->setText(text(n)); });
        return box;
    };
    int pcGb = static_cast<int>((qv::pcMemory(false) >> 20) / 1024), nowMb = static_cast<int>(c.memoryMb);
    int topMb = std::max({2048, pcGb * 3 / 4 * 1024, nowMb});
    auto *mem = new Slider(1024, topMb, 1024, nowMb, "Memory");
    row(w, "Memory", QString("Quin takes it as it needs it. This PC has %1 GB.").arg(qRound(static_cast<double>((qv::pcMemory(false) >> 20)) / 1024)), valued(mem, [](int n) { return n % 1024 ? QString::number(n / 1024.0, 'f', 1) + " GB" : QString("%1 GB").arg(n / 1024); }));
    connect(mem, &QAbstractSlider::valueChanged, this, [this](int n) { m_.config.memoryMb = static_cast<uint32_t>(n); });
    int threads = std::max(1u, std::thread::hardware_concurrency());
    auto *cpu = new Slider(1, std::max({2, std::min(threads, MachineConfig::kMaxCpus), c.cpus}), 1, c.cpus, "Processors");
    row(w, "Processors", QString("This PC has %1. Quin can use up to %2.").arg(threads).arg(MachineConfig::kMaxCpus), valued(cpu, [](int n) { return QString::number(n); }));
    connect(cpu, &QAbstractSlider::valueChanged, this, [this](int n) { m_.config.cpus = n; });

    w = card("Screen");
    QString cardText = cardName();
    auto *gpu = new Segments({cardText.isEmpty() ? "Graphics card" : cardText, "Processor"}, c.gpu ? 0 : 1, "Graphics");
    row(w, "Drawing", cardText.isEmpty() ? "No usable graphics card was found, so Quin draws with the processor" : "The graphics card is faster", gpu);
    gpu->changed = [this](int i) { m_.config.gpu = i == 0; };
    QSize pc = pcScreen();
    static const QSize kSizes[] = {{3840, 2160}, {3440, 1440}, {2560, 1440}, {1920, 1200}, {1920, 1080}, {1600, 900}, {1366, 768}, {1280, 720}};
    QStringList sizes{"Same as the window", "As set in Quin", QString("Same as this PC (%1 × %2)").arg(pc.width()).arg(pc.height())};
    std::vector<QSize> fixed;
    int at = m_.size == SavedMachine::Size::Pc ? 2 : m_.size == SavedMachine::Size::Quin ? 1 : 0;
    QSize own(static_cast<int>(c.width), static_cast<int>(c.height));
    auto addSize = [&](QSize s) {
        if (m_.size == SavedMachine::Size::Fixed && s == own) at = static_cast<int>(sizes.size());
        fixed.push_back(s);
        sizes << QString("%1 × %2").arg(s.width()).arg(s.height());
    };
    for (QSize s : kSizes) addSize(s);
    if (m_.size == SavedMachine::Size::Fixed && !at) addSize(own);
    auto *size = new Select(sizes, at, "Screen size");
    row(w, "Size", "The window can be any size. With the first choice Quin follows it", size);
    size->changed = [this, fixed](int i) {
        m_.size = i == 0 ? SavedMachine::Size::Window : i == 1 ? SavedMachine::Size::Quin : i == 2 ? SavedMachine::Size::Pc : SavedMachine::Size::Fixed;
        if (i > 2) { m_.config.width = static_cast<uint32_t>(fixed[static_cast<size_t>(i - 3)].width()); m_.config.height = static_cast<uint32_t>(fixed[static_cast<size_t>(i - 3)].height()); }
    };
    auto *full = new Toggle(m_.fullScreen, "Start in full screen");
    row(w, "Start in full screen", "Right Ctrl + F11 changes it at any time", full);
    connect(full, &QAbstractButton::toggled, this, [this](bool b) { m_.fullScreen = b; });

    w = card("Connections");
    using Sound = MachineConfig::Sound;
    auto *sound = new Select({"Speakers and microphones", "Silent", "No sound card"}, c.sound == Sound::Off ? 2 : c.sound == Sound::Silent ? 1 : 0, "Sound");
    row(w, "Sound", "The microphone is only on while Quin records", sound);
    sound->changed = [this](int i) { m_.config.sound = i == 0 ? Sound::Pc : i == 1 ? Sound::Silent : Sound::Off; };
    auto *net = new Toggle(c.network, "Network");
    row(w, "Network", "", net);
    connect(net, &QAbstractButton::toggled, this, [this](bool b) { m_.config.network = b; });
    auto *clip = new Toggle(c.clipboard, "One clipboard");
    row(w, "One clipboard", "What you copy here can be pasted in Quin, and the other way round", clip);
    connect(clip, &QAbstractButton::toggled, this, [this](bool b) { m_.config.clipboard = b; });
    auto *usb = new Toggle(c.drives, "USB drives");
    row(w, "USB drives", "Drives plugged into this PC show up in Quin", usb);
    connect(usb, &QAbstractButton::toggled, this, [this](bool b) { m_.config.drives = b; });
    auto *addFolder = new Button("Add…");
    row(w, "Shared folders", "In Quin they are under /media", addFolder);
    folders_ = new QVBoxLayout;
    folders_->setContentsMargins(14, 0, 14, 0);
    static_cast<QVBoxLayout *>(w->layout())->addLayout(folders_);
    connect(addFolder, &QAbstractButton::clicked, this, [this] {
        QString d = QFileDialog::getExistingDirectory(window(), "Choose a folder for Quin");
        std::string err;
        if (!d.isEmpty() && !m_.change("share", '+', d.toStdString(), err)) complain(QString::fromStdString(err));
        fillLists();
    });
    auto *addPort = new QWidget;
    auto *ph = new QHBoxLayout(addPort);
    ph->setContentsMargins(0, 0, 0, 0);
    ph->setSpacing(6);
    auto *portText = field("", "Ports, like 2222:22", 110);
    portText->setPlaceholderText("2222:22");
    auto *portAdd = new Button("Add");
    ph->addWidget(portText);
    ph->addWidget(portAdd);
    row(w, "Ports", "A port of this PC that leads to one of Quin's", addPort);
    ports_ = new QVBoxLayout;
    ports_->setContentsMargins(14, 0, 14, 0);
    static_cast<QVBoxLayout *>(w->layout())->addLayout(ports_);
    auto takePort = [this, portText] {
        std::string err;
        if (portText->text().isEmpty()) return;
        if (m_.change("forward", '+', portText->text().trimmed().toStdString(), err)) portText->clear();
        else complain(QString::fromStdString(err));
        fillLists();
    };
    connect(portAdd, &QAbstractButton::clicked, this, takePort);
    connect(portText, &QLineEdit::returnPressed, this, takePort);
    fillLists();

    w = card("Engine");
    auto *engine = new Select({"Automatic", "QuinVM", "QEMU"}, static_cast<int>(m_.engine), "Engine");
    row(w, "Runs with", "Automatic is QuinVM, and QEMU on a PC that cannot run it", engine);
    engine->changed = [this](int i) { m_.engine = static_cast<SavedMachine::Engine>(i); };
    cards_->addStretch();
    scroll->setWidget(inside);
    inside->setAutoFillBackground(false);          // the scroll area switches it on again
    all->addWidget(scroll, 1);

    auto *foot = new QHBoxLayout;
    foot->setContentsMargins(28, 12, 20, 16);
    foot->setSpacing(8);
    problem_ = label("", 13);
    problem_->setWordWrap(true);
    foot->addWidget(problem_, 1);
    auto button = [&](const QString &t, Button::Kind k, std::function<void()> f) {
        auto *b = new Button(t, k);
        connect(b, &QAbstractButton::clicked, this, f);
        foot->addWidget(b);
    };
    if (canCancel) button("Cancel", Button::Quiet, [this] { if (cancelled) cancelled(); });
    if (isNew_) {
        button("Create", Button::Quiet, [this] { finish(false); });
        button("Create and start", Button::Primary, [this] { finish(true); });
    } else button("Save", Button::Primary, [this] { finish(false); });
    all->addLayout(foot);
}

QWidget *SetupPage::card(const QString &title)
{
    cards_->addSpacing(title.isEmpty() ? 14 : 20);
    if (!title.isEmpty()) { cards_->addWidget(label(title, 12, true, QFont::Medium)); cards_->addSpacing(7); }
    auto *c = new Card;
    auto *l = new QVBoxLayout(c);
    l->setContentsMargins(0, 0, 0, 0);
    l->setSpacing(0);
    cards_->addWidget(c);
    return c;
}

QWidget *SetupPage::row(QWidget *card, const QString &name, const QString &note, QWidget *control)
{
    auto *r = new QWidget;
    auto *h = new QHBoxLayout(r);
    h->setContentsMargins(14, 9, 14, 9);
    h->setSpacing(16);
    auto *t = new QVBoxLayout;
    t->setSpacing(1);
    t->addStretch();
    t->addWidget(label(name));
    if (!note.isEmpty()) {
        auto *n = label(note, 12, true);
        n->setObjectName("note");
        n->setWordWrap(true);
        t->addWidget(n);
    }
    t->addStretch();
    h->addLayout(t, 1);
    if (control) h->addWidget(control, 0, Qt::AlignVCenter);
    r->setMinimumHeight(48);
    static_cast<Card *>(card)->rows.push_back(r);
    card->layout()->addWidget(r);
    return r;
}

void SetupPage::fillLists()
{
    auto entry = [this](QVBoxLayout *to, const QString &text, QWidget *extra, std::function<void()> remove) {
        auto *w = new QWidget;
        auto *h = new QHBoxLayout(w);
        h->setContentsMargins(0, 0, 0, 6);
        h->setSpacing(8);
        auto *l = label(text, 13, true);
        l->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        l->setToolTip(text);
        h->addWidget(l, 1);
        if (extra) h->addWidget(extra);
        auto *x = new Button("", Button::Plain, "close");
        x->setHeight(26);
        x->setAccessibleName("Remove " + text);
        connect(x, &QAbstractButton::clicked, this, [this, remove] { remove(); fillLists(); });
        h->addWidget(x);
        to->addWidget(w);
    };
    clear(folders_);
    clear(ports_);
    for (size_t i = 0; i < m_.config.folders.size(); i++) {
        auto &f = m_.config.folders[i];
        auto *s = new Select({"Quin can change it", "Read only"}, f.readOnly, "Access");
        s->changed = [this, i](int n) { m_.config.folders[i].readOnly = n == 1; };
        entry(folders_, shortPath(f.path), s, [this, p = f.path] { std::string e; m_.change("share", '-', p, e); });
    }
    for (auto &f : m_.config.forwards)
        entry(ports_, QString("%1 on this PC leads to %2 in Quin").arg(f.host).arg(f.guest), nullptr, [this, f] { std::string e; m_.change("forward", '-', std::to_string(f.host) + ":" + std::to_string(f.guest), e); });
}

void SetupPage::pickDisk(int i)
{
    if (i >= static_cast<int>(disks_.size())) {
        QString f = QFileDialog::getOpenFileName(window(), "Choose a Quin disk", QDir::homePath(), "Disks (*.ext2 *.img *.raw *.qcow2);;All files (*)");
        if (f.isEmpty()) { diskSelect_->setIndex(std::max(0, disk_)); return; }
        disks_.push_back({QFileInfo(f).fileName(), shortPath(f.toStdString()) + ", used where it is. " + roomOf(f.toStdString()), Store::DiskFrom::Path, f.toStdString()});
        QStringList names;
        for (auto &d : disks_) names << d.text;
        diskSelect_->setItems(names << "Another disk file…");
        i = static_cast<int>(disks_.size()) - 1;
        diskSelect_->setIndex(i);
    }
    disk_ = i;
    diskNote_->setText(disks_[static_cast<size_t>(i)].note);
    showStorage();
}

void SetupPage::showStorage()
{
    if (sizeRow_) sizeRow_->setVisible(disk_ >= 0 && disks_[static_cast<size_t>(disk_)].from == Store::DiskFrom::Fresh);
    if (!storageNote_) return;
    bool there = storage_.empty() && disk_ >= 0 && disks_[static_cast<size_t>(disk_)].from == Store::DiskFrom::Path;
    std::string at = there ? disks_[static_cast<size_t>(disk_)].source : storage_.empty() ? usual_ : storage_;
    if (there) at = at.substr(0, at.rfind('/'));
    QString free = gb(freeSpace(at)) + " is free.";
    if (there) storageNote_->setText(shortPath(at) + ", where the disk is. " + free + " Choose a folder on any drive to give this machine a copy of its own");
    else storageNote_->setText(shortPath(at) + ". " + free + " The machine's own disk and its snapshots go there");
}

void SetupPage::complain(const QString &why)
{
    problem_->setText(why);
}

void SetupPage::finish(bool start)
{
    complain("");
    m_.name = name_->text().trimmed().toStdString();
    std::string err = m_.config.check();
    if (isNew_ && disk_ < 0 && err.empty()) err = "Choose a disk for Quin";
    if (isNew_ && disk_ >= 0 && err.empty() && disks_[static_cast<size_t>(disk_)].from == Store::DiskFrom::Fresh && !m_.config.iso.empty() && !isWholeQuin(m_.config.iso))
        err = "This disc has only the part that starts Quin, not its programs. Choose the complete one above. It has about 2 GB.";
    if (!err.empty()) { complain(QString::fromStdString(err)); return; }
    if (!isNew_) { if (done) done(m_, Store::DiskFrom::Path, "", false); return; }
    auto d = disks_[static_cast<size_t>(disk_)];
    if (d.from == Store::DiskFrom::Fresh) d.source = std::to_string(size_);
    m_.storage = storage_;
    if (done) done(m_, d.from == Store::DiskFrom::Path && !storage_.empty() ? Store::DiskFrom::Copy : d.from, d.source, start);
}
