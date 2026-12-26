#include "library.h"
#include "../engine/control.h"
#include "../engine/disk/fresh.h"
#include "../machines/qemu.h"
#include "develop.h"
#include "setup.h"
#include <QApplication>
#include <QCloseEvent>
#include <QDateTime>
#include <QDesktopServices>
#include <QFile>
#include <QFileInfo>
#include <QPainter>
#include <QPainterPath>
#include <QScrollArea>
#include <QScrollBar>
#include <QTextStream>
#include <QTimer>
#include <QUrl>

using namespace qv;
using namespace kit;

namespace {

constexpr const char *kGreen = "#3fb950";

QString gb(uint64_t b) { return b < 1000000 ? QString("less than 1 MB") : b < 1000000000 ? QString("%1 MB").arg(b / 1000000) : QString("%1 GB").arg(b / 1e9, 0, 'f', 1); }
QString q(const std::string &s) { return QString::fromStdString(s); }

QString since(long s)
{
    if (s < 60) return "less than a minute";
    if (s < 3600) return QString("%1 min").arg(s / 60);
    return QString("%1 h %2 min").arg(s / 3600).arg(s % 3600 / 60);
}

QString day(const QDateTime &t)
{
    qint64 days = t.date().daysTo(QDate::currentDate());
    return days == 0 ? "today at " + t.toString("HH:mm") : days == 1 ? "yesterday at " + t.toString("HH:mm") : t.toString("d MMM yyyy");
}

QString snapshotName(const Snapshot &x)
{
    if (!x.name.empty()) return q(x.name);
    QString t = day(QDateTime::fromSecsSinceEpoch(x.time));
    return t.left(1).toUpper() + t.mid(1);
}

// in the middle of a question
QString quoted(const Snapshot &x) { return x.name.empty() ? "the one from " + day(QDateTime::fromSecsSinceEpoch(x.time)) : "“" + q(x.name) + "”"; }

QString lastRun(const QString &log)
{
    QFileInfo f(log);
    if (!f.exists()) return "Has not run yet";
    return "Off, last used " + day(f.lastModified());
}

// The picture of a machine's screen, or a laptop where there is none yet.
class Preview final : public QWidget {
public:
    Preview(int radius, QWidget *parent = nullptr) : QWidget(parent), radius_(radius) { setAttribute(Qt::WA_TransparentForMouseEvents); }
    void load(const QString &file, bool on)
    {
        QDateTime t = QFileInfo(file).lastModified();
        if (file != file_ || t != time_) {
            file_ = file;
            time_ = t;
            image_ = QPixmap(file);
            small_ = {};
            update();
        }
        if (on != on_) { on_ = on; update(); }
    }
private:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        QPainterPath path;
        path.addRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), radius_, radius_);
        p.fillPath(path, colors().dark ? QColor("#0f0f11") : QColor("#e9e9ec"));
        if (!image_.isNull()) {
            qreal d = devicePixelRatio();
            if (small_.isNull() || small_.width() < width() * d) {
                small_ = image_.scaled(size() * d, Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation);
                small_.setDevicePixelRatio(d);
            }
            p.save();
            p.setClipPath(path);
            QSizeF s = small_.size() / d;
            p.setOpacity(on_ ? 1 : 0.55);
            p.drawPixmap(QPointF((width() - s.width()) / 2, (height() - s.height()) / 2), small_);
            p.restore();
        } else {
            int n = std::clamp(height() / 4, 14, 56);
            p.drawPixmap((width() - n) / 2, (height() - n) / 2, glyph("laptop", n, colors().dark ? QColor("#4a4a50") : QColor("#b9b9be"), devicePixelRatio()));
        }
        p.setPen(QPen(colors().line, 1));
        p.setBrush(Qt::NoBrush);
        p.drawPath(path);
    }
    void resizeEvent(QResizeEvent *) override { small_ = {}; }
    int radius_;
    bool on_ = false;
    QString file_;
    QDateTime time_;
    QPixmap image_, small_;
};

// Keeps the shape of a screen in whatever room there is.
class Fitted final : public QWidget {
public:
    explicit Fitted(QWidget *child) : child_(child) { child->setParent(this); setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding); setMinimumHeight(120); }
private:
    void resizeEvent(QResizeEvent *) override { QSize s = QSize(16, 9).scaled(size(), Qt::KeepAspectRatio); child_->setGeometry(0, 0, s.width(), s.height()); setMaximumHeight(std::max(120, width() * 9 / 16)); }
    QWidget *child_;
};

// One line that ends in … where there is no room for all of it.
class OneLine final : public QWidget {
public:
    explicit OneLine(const QString &t) : text_(t) { setFixedHeight(18); setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed); setToolTip(t); }
private:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setFont(textFont(13));
        p.setPen(colors().text);
        p.drawText(rect(), Qt::AlignVCenter | Qt::AlignLeft, QFontMetrics(textFont(13)).elidedText(text_, Qt::ElideRight, width()));
    }
    QString text_;
};

class SideItem final : public QAbstractButton {
public:
    SideItem(const QString &name, const QString &picture, QWidget *parent) : QAbstractButton(parent), hover_(this), picture_(new Preview(4, this))
    {
        setText(name);
        setCheckable(true);
        setFocusPolicy(Qt::TabFocus);
        setFixedHeight(50);
        picture_->setGeometry(9, 9, 57, 32);
        file_ = picture;
    }
    void setState(const QString &s, bool on, bool paused) { picture_->load(file_, on); if (s == state_ && on == on_ && paused == paused_) return; state_ = s; on_ = on; paused_ = paused; update(); }
private:
    void enterEvent(QEnterEvent *) override { hover_.to(true); }
    void leaveEvent(QEvent *) override { hover_.to(false); }
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const Colors &c = colors();
        QColor f = isChecked() ? (c.dark ? QColor("#2b2b30") : QColor("#e6e6e9")) : c.hover;
        if (!isChecked()) f.setAlphaF(static_cast<float>(hover_.value() * 0.7));
        p.setPen(Qt::NoPen);
        p.setBrush(f);
        p.drawRoundedRect(rect(), 8, 8);
        QFontMetrics m(textFont(13, QFont::Medium));
        p.setFont(textFont(13, QFont::Medium));
        p.setPen(c.text);
        p.drawText(76, 21, m.elidedText(text(), Qt::ElideRight, width() - 86));
        int x = 76;
        if (on_) { p.setPen(Qt::NoPen); p.setBrush(paused_ ? c.dim : QColor(kGreen)); p.drawEllipse(QRectF(77, 31, 6, 6)); x = 89; }
        p.setFont(textFont(12));
        p.setPen(c.dim);
        p.drawText(x, 38, state_);
        if (hasFocus() && window()->testAttribute(Qt::WA_KeyboardFocusChange)) { p.setPen(QPen(c.text, 1.5)); p.setBrush(Qt::NoBrush); p.drawRoundedRect(QRectF(rect()).adjusted(1, 1, -1, -1), 7, 7); }
    }
    Fade hover_;
    Preview *picture_;
    QString file_, state_;
    bool on_ = false, paused_ = false;
};

// One snapshot: its picture, its name, when it was made and what it takes.
class SnapshotCard final : public QAbstractButton {
public:
    SnapshotCard(const Snapshot &x, const QString &picture, QWidget *parent) : QAbstractButton(parent), hover_(this), lost_(x.lost), picture_(new Preview(4, this))
    {
        setText(snapshotName(x));
        when_ = x.name.empty() ? (x.memory ? "Quin was running" : "Quin was off") : day(QDateTime::fromSecsSinceEpoch(x.time));
        when_[0] = when_[0].toUpper();
        size_ = lost_ ? "Cannot be used" : gb(x.bytes);
        setAccessibleName(text() + ", " + when_ + ", " + size_);
        setToolTip(lost_ ? "The disk was changed outside QuinVM after it, or this PC's disk was full" : text());
        setFocusPolicy(Qt::TabFocus);
        setCursor(Qt::ArrowCursor);
        setFixedSize(228, 68);
        picture_->setGeometry(9, 9, 89, 50);
        picture_->load(picture, !lost_);
    }
private:
    void enterEvent(QEnterEvent *) override { hover_.to(true); }
    void leaveEvent(QEvent *) override { hover_.to(false); }
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const Colors &c = colors();
        QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
        p.setPen(QPen(c.line, 1));
        p.setBrush(c.card);
        p.drawRoundedRect(r, 8, 8);
        QColor f = isDown() ? c.press : c.hover;
        if (!isDown()) f.setAlphaF(static_cast<float>(f.alphaF() * hover_.value()));
        p.setBrush(f);
        p.drawRoundedRect(r, 8, 8);
        QFont big = textFont(13, QFont::Medium), small = textFont(12);
        int room = width() - 108 - 10;
        p.setFont(big);
        p.setPen(lost_ ? c.dim : c.text);
        p.drawText(108, 23, QFontMetrics(big).elidedText(text(), Qt::ElideRight, room));
        p.setFont(small);
        p.setPen(c.dim);
        p.drawText(108, 40, QFontMetrics(small).elidedText(when_, Qt::ElideRight, room));
        p.drawText(108, 56, size_);
        if (hasFocus() && window()->testAttribute(Qt::WA_KeyboardFocusChange)) { p.setPen(QPen(c.text, 1.5)); p.setBrush(Qt::NoBrush); p.drawRoundedRect(r.adjusted(1, 1, -1, -1), 7, 7); }
    }
    Fade hover_;
    bool lost_;
    Preview *picture_;
    QString when_, size_;
};

// Cards side by side. The wheel moves them; a card that is cut off at the edge says that there are more.
class Strip final : public QScrollArea {
public:
    Strip()
    {
        setFrameShape(QFrame::NoFrame);
        setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        setFixedHeight(68);
        setFocusPolicy(Qt::NoFocus);
        setStyleSheet("QScrollArea, QScrollArea > QWidget > QWidget { background: transparent; }");
    }
private:
    void wheelEvent(QWheelEvent *e) override
    {
        QPoint d = e->pixelDelta().isNull() ? e->angleDelta() : e->pixelDelta();
        horizontalScrollBar()->setValue(horizontalScrollBar()->value() - (std::abs(d.x()) > std::abs(d.y()) ? d.x() : d.y()));
        e->accept();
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

} // namespace

Library::Library()
{
    setWindowTitle("QuinVM");
    setMinimumSize(760, 520);
    resize(980, 660);
    followDesktop([this] { build(); });
    store_.tidy();
    all_ = store_.list();
    if (!all_.empty()) at_ = all_.front().id;
    build();
    watcher_ = std::thread([this] { watch(); });
}

Library::~Library()
{
    stopJobs_ = true;
    { std::lock_guard g(m_); quit_ = true; }
    wake_.notify_all();
    watcher_.join();
    for (auto &t : jobs_) t.join();
}

const SavedMachine *Library::current() const
{
    for (auto &m : all_) if (m.id == at_) return &m;
    return nullptr;
}

// ── the window ──────────────────────────────────────────────────────────────

void Library::build()
{
    if (setup_ && layout()) { update(); return; }      // somebody is filling it in: the new colours wait until it is closed
    delete layout();
    for (QObject *o : children()) if (auto *w = qobject_cast<QWidget *>(o); w && !dynamic_cast<Sheet *>(w)) { w->hide(); w->deleteLater(); }
    sideKey_ = pageKey_ = "";
    page_ = nullptr;
    auto *all = new QHBoxLayout(this);
    all->setContentsMargins(0, 0, 0, 0);
    all->setSpacing(0);
    side_ = new QWidget;
    side_->setFixedWidth(236);
    auto *sl = new QVBoxLayout(side_);
    sl->setContentsMargins(10, 0, 10, 12);
    sl->setSpacing(0);
    auto *top = dragBar();
    top->setFixedHeight(48);
    auto *tl = new QHBoxLayout(top);
    tl->setContentsMargins(9, 0, 0, 0);
    tl->addWidget(label("QuinVM", 14, false, QFont::DemiBold));
    tl->addStretch();
    sl->addWidget(top);
    list_ = new QWidget;
    auto *ll = new QVBoxLayout(list_);
    ll->setContentsMargins(0, 0, 0, 0);
    ll->setSpacing(2);
    sl->addWidget(list_);
    sl->addStretch();
    sideFoot_ = new QHBoxLayout;
    auto *add = new Button("New machine", Button::Quiet, "plus");
    connect(add, &QAbstractButton::clicked, this, [this] { newMachine(); });
    sideFoot_->addWidget(add);
    sideFoot_->addStretch();
    sl->addLayout(sideFoot_);
    all->addWidget(side_);

    auto *r = new QWidget;
    right_ = new QVBoxLayout(r);
    right_->setContentsMargins(0, 0, 0, 0);
    right_->setSpacing(0);
    auto *bar = titleBar();
    right_->addWidget(bar);
    all->addWidget(r, 1);
    showSide();
    if (all_.empty()) newMachine(); else showMachine();
}

void Library::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    paintFrame(p, side_ && side_->isVisible() ? side_->width() : 0);
}

void Library::changeEvent(QEvent *e)
{
    if (e->type() == QEvent::ActivationChange && isActiveWindow()) { { std::lock_guard g(m_); look_ = true; } wake_.notify_all(); }
    QWidget::changeEvent(e);
}

void Library::closeEvent(QCloseEvent *e)
{
    if (!busy_.empty()) for (auto &b : busy_) if (b.second == "Copying") { e->ignore(); return; }      // the sheet with Stop is up
    e->accept();
}

void Library::keyPressEvent(QKeyEvent *e)
{
    bool ctrl = e->modifiers() == Qt::ControlModifier;
    if (ctrl && e->key() == Qt::Key_N && !setup_) newMachine();
    else if (ctrl && (e->key() == Qt::Key_Q || e->key() == Qt::Key_W)) close();
    else if (!setup_ && (e->key() == Qt::Key_Up || e->key() == Qt::Key_Down) && !all_.empty()) {
        int i = 0, n = static_cast<int>(all_.size());
        for (int k = 0; k < n; k++) if (all_[static_cast<size_t>(k)].id == at_) i = k;
        at_ = all_[static_cast<size_t>(std::clamp(i + (e->key() == Qt::Key_Up ? -1 : 1), 0, n - 1))].id;
        showSide();
        showMachine();
    }
    else if (!setup_ && (e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter)) { if (auto *m = current(); m && !m->isTemplate && !live(m->id).running) { auto copy = *m; start(copy); } }
    else QWidget::keyPressEvent(e);
}

void Library::setPage(QWidget *w)
{
    if (page_) { page_->hide(); page_->deleteLater(); }
    page_ = w;
    right_->addWidget(w, 1);
    w->show();
}

// ── how the machines are ────────────────────────────────────────────────────

void Library::watch()
{
    int round = 0;
    std::unique_lock g(m_);
    while (!quit_) {
        bool look = look_;
        std::string picture = pictureOf_;
        g.unlock();
        auto all = store_.list();
        std::map<std::string, Live> live;
        std::map<std::string, Saves> saves;
        for (auto &m : all) {
            std::string r;
            if (!m.isTemplate) saves[m.id] = readSaves(m);
            if (m.isTemplate || !ControlServer::ask(ControlServer::pathFor(m.id), "status", r, 800)) continue;
            Live l;
            l.running = true;
            l.paused = r.rfind("ok paused", 0) == 0;
            l.qemu = r.find("engine=qemu") != std::string::npos;
            l.linked = r.find(" link=yes") != std::string::npos;
            if (size_t i = r.find("screen="); i != std::string::npos) sscanf(r.c_str() + i, "screen=%dx%d", &l.w, &l.h);
            if (size_t i = r.find(" up="); i != std::string::npos) l.up = atol(r.c_str() + i + 4);
            // A fresh picture of the one on the page, and now and then of the others. Not while nobody looks.
            if (look && !l.paused && l.up > 1 && (m.id == picture ? round % 2 == 0 : round % 15 == 0))
                ControlServer::ask(ControlServer::pathFor(m.id), "thumbnail 1120 " + store_.preview(m.id), r, 3000);
            live[m.id] = l;
        }
        round++;
        g.lock();
        if (quit_) break;
        QMetaObject::invokeMethod(this, [this, all, live, saves] { news(all, live, saves); }, Qt::QueuedConnection);
        wake_.wait_for(g, std::chrono::milliseconds(look_ ? 1000 : 3000));
    }
}

Saves Library::readSaves(const SavedMachine &m) const
{
    std::string at = store_.snapshots(m.id);
    Saves s;
    s.away = SnapDisk::isSuspended(at);
    for (auto &x : SnapDisk::read(at)) if (x.stage == Snapshot::Whole) s.all.push_back(x);
    std::reverse(s.all.begin(), s.all.end());
    return s;
}

void Library::news(std::vector<SavedMachine> all, std::map<std::string, Live> now, std::map<std::string, Saves> saves)
{
    for (auto &m : all_)                               // one that ended with something to say
        if (live(m.id).running && !now[m.id].running && !busy_.count(m.id)) {
            QFile f(q(store_.problemFile(m.id)));
            if (f.open(QIODevice::ReadOnly)) { std::string why = f.readAll().toStdString(); f.close(); f.remove(); problem(q(m.name) + " stopped", why); }
        }
    bool none = all_.empty() && !all.empty();
    all_ = std::move(all);
    live_ = std::move(now);
    saves_ = std::move(saves);
    { std::lock_guard g(m_); look_ = isActiveWindow() && !isMinimized(); pictureOf_ = setup_ ? "" : at_; }
    if (!current()) at_ = all_.empty() ? "" : all_.front().id;
    showSide();
    if (all_.empty() && !setup_) { newMachine(); return; }
    if (none && setup_ && first_) { /* made from a terminal meanwhile: leave the page alone */ }
    if (!setup_) showMachine();
    tick();
}

void Library::showSide()
{
    side_->setVisible(!all_.empty());
    QString key;
    for (auto &m : all_) key += q(m.id) + "\n" + q(m.name) + (m.isTemplate ? "\nt\n" : "\n\n");
    if (key != sideKey_ || !list_->layout()->count()) {
        sideKey_ = key;
        clear(list_->layout());
        bool templates = false;
        for (auto &m : all_) {
            if (m.isTemplate && !templates) {
                templates = true;
                auto *t = label("Templates", 12, true, QFont::Medium);
                t->setContentsMargins(9, 12, 0, 5);
                list_->layout()->addWidget(t);
            }
            auto *i = new SideItem(q(m.name), q(store_.preview(m.id)), list_);
            i->setObjectName(q(m.id));
            connect(i, &QAbstractButton::clicked, this, [this, id = m.id] {
                at_ = id;
                if (setup_) leaveSetup();
                showSide();
                showMachine();
                { std::lock_guard g(m_); pictureOf_ = id; }
                wake_.notify_all();
            });
            list_->layout()->addWidget(i);
        }
    }
    for (auto &m : all_)
        if (auto *i = static_cast<SideItem *>(list_->findChild<QWidget *>(q(m.id), Qt::FindDirectChildrenOnly))) {
            Live l = live(m.id);
            auto b = busy_.find(m.id);
            i->setChecked(m.id == at_ && (!setup_ || !first_));
            i->setState(b != busy_.end() ? b->second : m.isTemplate ? gb(diskUse(m.config.disk)) : l.paused ? "Paused" : l.running ? "Running" : saves(m.id).away ? "Saved" : "Off", l.running, l.paused);
        }
    update();
}

void Library::showMachine()
{
    const SavedMachine *p = current();
    if (!p || setup_) return;
    SavedMachine m = *p;
    Live l = live(m.id);
    Saves kept = saves(m.id);
    bool busy = busy_.count(m.id);
    QString key = q(m.id + "\n" + m.text()) + (l.running ? l.paused ? "p" : "r" : "o") + (kept.away ? "a" : "") + (busy ? "b" : "") + (l.qemu ? "q" : "");
    for (auto &x : kept.all) key += QString("\n%1 %2 %3 ").arg(x.id).arg(x.lost).arg(gb(x.bytes)) + q(x.name);
    if (key == pageKey_ && page_) return;
    pageKey_ = key;

    auto *w = new QWidget;
    auto *v = new QVBoxLayout(w);
    v->setContentsMargins(28, 0, 28, 24);
    v->setSpacing(0);
    auto *head = new QHBoxLayout;
    head->setSpacing(8);
    auto *names = new QVBoxLayout;
    names->setSpacing(2);
    auto *title = label(QFontMetrics(textFont(20, QFont::DemiBold)).elidedText(q(m.name), Qt::ElideRight, 380), 20, false, QFont::DemiBold);
    names->addWidget(title);
    state_ = label("", 13, true);
    names->addWidget(state_);
    head->addLayout(names, 1);
    auto button = [&](const QString &text, Button::Kind k, const QString &ic, std::function<void()> f) {
        auto *b = new Button(text, k, ic);
        b->setEnabled(!busy);
        connect(b, &QAbstractButton::clicked, this, f);
        head->addWidget(b, 0, Qt::AlignVCenter);
        return b;
    };
    auto *more = button("More", Button::Quiet, "", [] {});
    more->setArrow(true);
    connect(more, &QAbstractButton::clicked, this, [this, more, m] { moreMenu(more, m); });
    if (m.isTemplate) button("New machine from it", Button::Primary, "plus", [this, m] { copy(m, false); });
    else if (l.running) {
        if (l.paused) button("Resume", Button::Quiet, "play", [this, m] { send(m.id, "resume"); });
        else button("Pause", Button::Quiet, "pause", [this, m] { send(m.id, "pause"); });
        if (!l.qemu) button("Save", Button::Quiet, "save", [this, m] { save(m); })->setToolTip("Closes Quin and goes on from exactly here the next time");
        button("Switch off", Button::Primary, "power", [this, m] { switchOff(m, false); });
    } else {
        button("Settings", Button::Quiet, "settings", [this, m] { edit(m); });
        button(kept.away ? "Resume" : "Start", Button::Primary, "play", [this, m] { start(m); });
    }
    v->addLayout(head);
    v->addSpacing(18);
    auto *pic = new Preview(10);
    preview_ = pic;
    v->addWidget(new Fitted(pic), 1000);
    v->addSpacing(18);

    const MachineConfig &c = m.config;
    std::vector<std::pair<QString, QString>> facts;
    std::string version = quinVersion(c.iso);
    facts.push_back({"Quin", !c.kernel.empty() ? QString("Test kernel") : version.empty() ? QFileInfo(q(c.iso)).fileName() : q(version)});
    facts.push_back({"Memory", QString("%1 GB").arg(c.memoryMb / 1024.0, 0, 'g', 3)});
    facts.push_back({"Processors", QString::number(c.cpus)});
    facts.push_back({"Drawing", c.gpu ? "Graphics card" : "Processor"});
    facts.push_back({"Size", m.size == SavedMachine::Size::Pc ? QString("Same as this PC") : m.size == SavedMachine::Size::Window ? QString("Same as the window") : m.size == SavedMachine::Size::Quin ? QString("As set in Quin") : QString("%1 × %2").arg(c.width).arg(c.height)});
    facts.push_back({"Sound", c.sound == MachineConfig::Sound::Off ? "None" : c.sound == MachineConfig::Sound::Silent ? "Silent" : "On"});
    facts.push_back({"Network", c.network ? "On" : "Off"});
    facts.push_back({"Folders", c.folders.empty() ? QString("None shared") : QString("%1 shared").arg(c.folders.size())});
    std::string base = Disk::backingOf(c.disk);
    QString from;
    for (auto &t : all_) if (t.isTemplate && t.config.disk == base) from = ", on " + q(t.name);
    facts.push_back({"Disk", gb(diskUse(c.disk)) + (m.ownDisk ? from : from + ", " + QFileInfo(q(c.disk)).fileName())});
    auto *grid = new QGridLayout;
    grid->setHorizontalSpacing(16);
    grid->setVerticalSpacing(8);
    for (size_t i = 0; i < facts.size(); i++) {
        int col = static_cast<int>(i % 3) * 2, row = static_cast<int>(i / 3);
        grid->addWidget(label(facts[i].first, 13, true), row, col);
        grid->addWidget(new OneLine(facts[i].second), row, col + 1);
        grid->setColumnStretch(col + 1, 1);
    }
    v->addLayout(grid);
    if (!m.isTemplate && !c.disk.empty() && ((!l.qemu && m.engine != SavedMachine::Engine::Qemu) || !kept.all.empty())) { v->addSpacing(16); v->addWidget(snapshotRow(m, busy)); }
    v->addStretch();
    setPage(w);
    tick();
}

QWidget *Library::snapshotRow(const SavedMachine &m, bool busy)
{
    Saves kept = saves(m.id);
    Live l = live(m.id);
    auto *w = new QWidget;
    auto *v = new QVBoxLayout(w);
    v->setContentsMargins(0, 0, 0, 0);
    v->setSpacing(8);
    auto *head = new QHBoxLayout;
    head->setSpacing(8);
    head->addWidget(label("Snapshots", 13, false, QFont::Medium));
    uint64_t sum = 0;
    for (auto &x : kept.all) sum += x.bytes;
    head->addWidget(label(kept.all.empty() ? "Go back to any moment you keep" : gb(sum), 13, true));
    head->addStretch();
    if (!l.qemu && m.engine != SavedMachine::Engine::Qemu) {
        auto *add = new Button("New snapshot", Button::Quiet, "history");
        add->setHeight(28);
        add->setEnabled(!busy && !kept.away);
        if (kept.away) add->setToolTip("Resume Quin first");
        connect(add, &QAbstractButton::clicked, this, [this, m] { newSnapshot(m); });
        head->addWidget(add);
    }
    v->addLayout(head);
    if (kept.all.empty()) return w;
    auto *strip = new Strip;
    auto *in = new QWidget;
    auto *row = new QHBoxLayout(in);
    row->setContentsMargins(0, 0, 0, 0);
    row->setSpacing(8);
    for (auto &x : kept.all) {
        auto *card = new SnapshotCard(x, q(SnapDisk::picture(store_.snapshots(m.id), x.id)), in);
        card->setEnabled(!busy);
        connect(card, &QAbstractButton::clicked, this, [this, card, m, x] {
            std::vector<MenuItem> i;
            if (!x.lost && !live(m.id).qemu) i.push_back({"Go back to it…", "history", "", false, false, [this, m, x] { backTo(m, x); }});
            i.push_back({"Delete…", "trash", "", true, false, [this, m, x] { forget(m, x); }});
            showMenu(card, i);
        });
        row->addWidget(card);
    }
    in->adjustSize();
    strip->setWidget(in);
    v->addWidget(strip);
    return w;
}

void Library::tick()
{
    const SavedMachine *m = current();
    if (!m || setup_ || !state_ || !preview_) return;
    Live l = live(m->id);
    auto b = busy_.find(m->id);
    QString s = b != busy_.end() ? b->second + "…" : m->isTemplate ? "Template. New machines made from it are ready at once." :
        !l.running && saves(m->id).away ? "Saved " + day(QFileInfo(q(SnapDisk::suspendedFile(store_.snapshots(m->id)))).lastModified()) :
        !l.running ? lastRun(q(store_.logFile(m->id))) : (l.paused ? "Paused, on for " : "Running for ") + since(l.up) + (l.w > 1 ? QString(", %1 × %2").arg(l.w).arg(l.h) : "") + (l.qemu ? ", with QEMU" : "");
    if (state_->text() != s) state_->setText(s);
    static_cast<Preview *>(preview_.data())->load(q(store_.preview(m->id)), l.running || m->isTemplate || saves(m->id).away);
}

// ── setting up ──────────────────────────────────────────────────────────────

void Library::newMachine()
{
    if (setup_) return;
    first_ = true;
    auto *p = new SetupPage(store_, nullptr, !all_.empty());
    setup_ = p;
    pageKey_ = "";
    setPage(p);
    showSide();
    p->cancelled = [this] { leaveSetup(); };
    p->done = [this, p = QPointer<SetupPage>(p)](SavedMachine m, Store::DiskFrom from, std::string source, bool go) {
        auto made = std::make_shared<SavedMachine>(m);
        auto after = [this, made, go, p](bool ok, std::string why) {
            if (!ok) { if (p) p->complain(why == "Stopped" ? "" : q(why)); return; }
            at_ = made->id;
            all_ = store_.list();
            leaveSetup();
            if (go) start(*made);
        };
        std::string err;
        if (from == Store::DiskFrom::Copy || from == Store::DiskFrom::Fresh)
            work(from == Store::DiskFrom::Fresh ? "Making the disk" : "Copying the disk", [this, made, from, source](const Progress &pr, std::string &e) { return store_.create(*made, from, source, e, pr); }, after);
        else { bool ok = store_.create(*made, from, source, err); after(ok, err); }
    };
}

void Library::edit(const SavedMachine &m)
{
    first_ = false;
    auto *p = new SetupPage(store_, &m, true);
    setup_ = p;
    pageKey_ = "";
    setPage(p);
    p->cancelled = [this] { leaveSetup(); };
    p->done = [this, p = QPointer<SetupPage>(p)](SavedMachine changed, Store::DiskFrom, std::string, bool) {
        std::string err;
        if (!store_.save(changed, err)) { if (p) p->complain(q(err)); return; }
        all_ = store_.list();
        leaveSetup();
        if (saves(changed.id).away) problem("Kept for later", "Quin was saved while it ran and goes on as it was. The new settings count after you have switched it off once.");
    };
}

void Library::leaveSetup()
{
    setup_ = nullptr;
    build();                                           // light may have become dark meanwhile
}

// ── what the buttons do ─────────────────────────────────────────────────────

void Library::work(const QString &title, std::function<bool(const Progress &, std::string &)> job, std::function<void(bool, std::string)> then)
{
    auto stop = std::make_shared<std::atomic<bool>>(false);
    QPointer<Sheet> sheet;
    if (!title.isEmpty()) {
        sheet = new Sheet(this, title, "");
        sheet->setProgress(0);
        sheet->canEscape = false;
        sheet->add("Stop", Button::Quiet, [stop] { *stop = true; }, false);
        sheet->open();
        busy_["\n"] = "Copying";                       // closing the window waits for it
    }
    jobs_.emplace_back([this, stop, sheet, job, then] {
        std::string err;
        int last = -1;
        bool ok = job([&](double p) {
            if (int n = static_cast<int>(p * 200); n != last) {
                last = n;
                QMetaObject::invokeMethod(this, [sheet, p] { if (sheet) sheet->setProgress(p); }, Qt::QueuedConnection);
            }
            return !*stop && !stopJobs_;
        }, err);
        QMetaObject::invokeMethod(this, [this, sheet, then, ok, err] {
            if (sheet) { sheet->close(); busy_.erase("\n"); }
            then(ok, err);
        }, Qt::QueuedConnection);
    });
}

void Library::start(const SavedMachine &m, const std::vector<std::string> &extra, bool sure)
{
    if (busy_.count(m.id)) return;
    if (std::string warn = memoryWarning(m); !warn.empty() && !sure) {
        auto *s = new Sheet(this, "Not much memory is free", q(warn) + " The PC could become slow.");
        s->add("Cancel", Button::Quiet);
        s->add("Start anyway", Button::Primary, [this, m, extra] { start(m, extra, true); });
        s->open();
        return;
    }
    std::string no;
    if (auto d = sure || !extra.empty() || SnapDisk::isSuspended(store_.snapshots(m.id)) ? nullptr : Disk::open(m.config.disk, false, no); d && lacksPrograms(*d)) {
        d.reset();
        auto *s = new Sheet(this, "Most of Quin is missing here", "An older QuinVM made this machine's disk with only the part that starts Quin. It has no wallpapers, no music and only the old Browser. Make a new machine with \u201cA new disk\u201d from the complete disc, and copy your files over.");
        s->add("Cancel", Button::Quiet);
        s->add("Start anyway", Button::Primary, [this, m, extra] { start(m, extra, true); });
        s->open();
        return;
    }
    busy_[m.id] = "Starting";
    showSide();
    showMachine();
    tick();
    work("", [this, m, extra](const Progress &, std::string &err) { return startMachine(store_, m, extra, err); }, [this, m, extra](bool ok, std::string why) {
        busy_.erase(m.id);
        if (ok) live_[m.id].running = true;
        saves_[m.id] = readSaves(m);
        showSide();
        showMachine();
        tick();
        wake_.notify_all();
        if (!ok && extra.empty() && SnapDisk::isSuspended(store_.snapshots(m.id))) {
            auto *s = new Sheet(this, q(m.name) + " could not go on from where it was saved", q(why));
            s->add("Start fresh…", Button::Quiet, [this, m] { startFresh(m); });
            s->add("Close", Button::Primary);
            s->open();
        }
        else if (!ok) problem(q(m.name) + " could not start", why, extra.empty() && m.engine != SavedMachine::Engine::Qemu && qemuInstalled() ? &m : nullptr);
    });
}

void Library::startFresh(const SavedMachine &m)
{
    auto *s = new Sheet(this, "Start " + q(m.name) + " fresh?", "Quin starts as if its plug had been pulled when you saved it. Work that was open and not saved in an app is lost.");
    s->add("Cancel", Button::Quiet);
    s->add("Start fresh", Button::Primary, [this, m] { start(m, {"--fresh"}); })->setDanger(true);
    s->open();
}

// ── saving and snapshots ────────────────────────────────────────────────────

void Library::busy(const SavedMachine &m, const QString &doing, std::function<bool(std::string &)> job, const QString &failed)
{
    if (busy_.count(m.id)) return;
    busy_[m.id] = doing;
    showSide();
    showMachine();
    tick();
    work("", [job](const Progress &, std::string &err) { return job(err); }, [this, m, failed](bool ok, std::string why) {
        busy_.erase(m.id);
        saves_[m.id] = readSaves(m);
        if (isRunning(m.id)) live_[m.id].running = true; else live_.erase(m.id);
        showSide();
        showMachine();
        tick();
        wake_.notify_all();
        if (!ok) problem(failed, why);
    });
}

void Library::save(const SavedMachine &m)
{
    busy(m, "Saving", [this, m](std::string &err) {
        std::string r;
        ControlServer::ask(ControlServer::pathFor(m.id), "thumbnail 1120 " + store_.preview(m.id), r, 3000);
        return putAway(store_, m, err);
    }, q(m.name) + " was not saved");
}

void Library::newSnapshot(const SavedMachine &m)
{
    bool on = live(m.id).running;
    auto *s = new Sheet(this, "New snapshot", QString(on ? "Quin as it is now, with its open apps. It stands still for a moment." : "Quin's disk as it is now.") +
        " This PC has " + gb(freeSpace(store_.home(m))) + " free.");
    auto *name = field("", "Name", 356);
    name->setPlaceholderText("Name, if you like");
    name->setMaxLength(60);
    s->body()->addWidget(name);
    s->add("Cancel", Button::Quiet);
    s->add("Take snapshot", Button::Primary, [this, m, name] {
        std::string as = name->text().simplified().toStdString();
        busy(m, "Taking a snapshot", [this, m, as](std::string &err) { return takeSnapshot(store_, m, as, false, err); }, "There is no snapshot");
    });
    s->open();
    name->setFocus();
}

void Library::backTo(const SavedMachine &m, const Snapshot &x)
{
    bool away = saves(m.id).away;
    auto go = [this, m, x](bool first) {
        busy(m, "Going back", [this, m, x, first](std::string &err) {
            return (!first || takeSnapshot(store_, m, "Before going back", false, err)) && goBack(store_, m, x.id, err);
        }, "Quin did not go back");
    };
    auto *s = new Sheet(this, "Go back to " + quoted(x) + "?", QString(x.memory ? "Quin goes on from there, with the apps that were open. " : "Quin starts from the disk as it was. ") +
        "Everything done since then is lost, files too" + (away ? ", and so is what was saved when you closed it." : ", unless you keep the present as a snapshot first."));
    s->add("Cancel", Button::Quiet);
    s->add("Go back", away ? Button::Primary : Button::Quiet, [go] { go(false); })->setDanger(true);
    if (!away) s->add("Keep the present and go back", Button::Primary, [go] { go(true); });
    s->open();
}

void Library::forget(const SavedMachine &m, const Snapshot &x)
{
    auto *s = new Sheet(this, "Delete " + QString(x.name.empty() ? "" : "the snapshot ") + quoted(x) + "?", "You can no longer go back to it. Quin and the other snapshots stay as they are, and " + gb(x.bytes) + " become free.");
    s->add("Cancel", Button::Quiet);
    s->add("Delete", Button::Primary, [this, m, x] { busy(m, "Deleting a snapshot", [this, m, x](std::string &err) { return forgetSnapshot(store_, m, x.id, err); }, "It was not deleted"); })->setDanger(true);
    s->open();
}

void Library::switchOff(const SavedMachine &m, bool again)
{
    bool asks = live(m.id).linked;
    QString what = again ? "restarts" : "switches off";
    auto *s = new Sheet(this, (again ? "Restart " + q(m.name) : "Switch " + q(m.name) + " off") + "?",
        asks ? "Quin closes its apps and " + what + ". An app with unsaved work asks you first, in Quin's window." :
               "This Quin cannot be asked to do it by itself. Work that is not saved in it is lost. To keep it, use " + QString(again ? "Restart" : "Shut Down") + " inside Quin.");
    s->add("Keep running", Button::Quiet);
    s->add(again ? "Restart" : "Switch off", Button::Primary, [this, m, again, asks] { switchOffNow(m, again, !asks); })->setDanger(!asks);
    s->open();
}

void Library::switchOffNow(const SavedMachine &m, bool again, bool force)
{
    busy_[m.id] = again ? "Restarting" : "Switching off";
    showSide();
    showMachine();
    work("", [m, again, force](const Progress &, std::string &why) { return stopMachine(m.id, force, why, again) || !isRunning(m.id); }, [this, m, again, force](bool ok, std::string why) {
        busy_.erase(m.id);
        if (ok && !again) live_.erase(m.id);
        showSide();
        showMachine();
        tick();
        wake_.notify_all();
        if (ok) return;
        if (force) { problem(q(m.name) + " does not answer", "It is still running."); return; }
        auto *s = new Sheet(this, q(m.name) + " is still running", q(why));
        s->add(again ? "Restart now" : "Switch off now", Button::Quiet, [this, m, again] { switchOffNow(m, again, true); })->setDanger(true);
        s->add("OK", Button::Primary);
        s->open();
    });
}

void Library::send(const std::string &id, const std::string &line)
{
    work("", [id, line](const Progress &, std::string &) { std::string r; return ControlServer::ask(ControlServer::pathFor(id), line, r, 5000); }, [this](bool, std::string) { wake_.notify_all(); });
}

void Library::copy(const SavedMachine &m, bool asTemplate)
{
    bool instant = m.isTemplate || (asTemplate && m.ownDisk);
    QString text = m.isTemplate ? "Ready at once. Only what changes in it takes room." :
        instant ? q(m.name) + " as it is now, to make new machines from. It takes no extra room, and " + q(m.name) + " goes on as before." :
        "This copies its disk: " + gb(diskUse(m.config.disk)) + " of the " + gb(freeSpace(store_.home(m))) + " that is free.";
    auto *s = new Sheet(this, m.isTemplate ? "New machine from " + q(m.name) : asTemplate ? "Make a template" : "Make a copy of " + q(m.name), text);
    auto *name = field(q(store_.freeName(m.isTemplate ? "Quin" : asTemplate ? m.name + " template" : m.name + " copy")), "Name", 356);
    name->setMaxLength(60);
    name->selectAll();
    auto *bad = label("", 12);
    bad->setWordWrap(true);
    bad->hide();
    s->body()->addWidget(name);
    s->body()->addWidget(bad);
    s->add("Cancel", Button::Quiet);
    auto go = [this, m, asTemplate, instant, name, bad, s] {
        std::string wish = name->text().trimmed().toStdString();
        auto made = std::make_shared<SavedMachine>();
        auto job = [this, m, asTemplate, wish, made](const Progress &p, std::string &err) {
            return asTemplate ? store_.makeTemplate(m, wish, *made, err, p) : store_.clone(m, wish, *made, err, p);
        };
        auto after = [this, made](bool ok, std::string why) {
            if (!ok) { if (why != "Stopped") problem("That did not work", why); return; }
            at_ = made->id;
            all_ = store_.list();
            showSide();
            showMachine();
            tick();
        };
        if (instant) {
            std::string err;
            if (!job({}, err)) { bad->setText(q(err)); bad->show(); s->open(); return; }
            s->close();
            after(true, "");
        } else { s->close(); work("Copying the disk", job, after); }
    };
    s->add(m.isTemplate ? "Create" : asTemplate ? "Make template" : "Copy", Button::Primary, go, false);
    s->open();
    name->setFocus();
}

void Library::trash(const SavedMachine &m)
{
    std::string err;
    if (!store_.mayRemove(m, err)) { problem("It cannot be deleted yet", err); return; }
    auto *s = new Sheet(this, "Delete " + q(m.name) + "?", m.ownDisk ? "It goes to this PC's rubbish bin with its disk (" + gb(diskUse(m.config.disk)) + ") and everything in it." :
        "Its settings go to this PC's rubbish bin. The disk " + QFileInfo(q(m.config.disk)).fileName() + " is not QuinVM's and stays where it is.");
    s->add("Cancel", Button::Quiet);
    s->add("Delete", Button::Primary, [this, m] {
        std::string why;
        if (!store_.mayRemove(m, why)) { problem("It cannot be deleted yet", why); return; }
        if (!m.storage.empty() && QFileInfo::exists(q(m.storage)) && !QFile::moveToTrash(q(m.storage))) { problem("It was not deleted", "This PC's rubbish bin cannot take its disk. For good: quinvm delete " + m.id); return; }
        if (!QFile::moveToTrash(q(store_.folder(m.id)))) { problem("It was not deleted", "This PC's rubbish bin cannot take it. For good: quinvm delete " + m.id); return; }
        all_ = store_.list();
        at_ = all_.empty() ? "" : all_.front().id;
        showSide();
        if (all_.empty()) newMachine(); else { showMachine(); tick(); }
    })->setDanger(true);
    s->open();
}

void Library::moreMenu(QWidget *anchor, const SavedMachine &m)
{
    Live l = live(m.id);
    std::vector<MenuItem> i;
    if (m.isTemplate) i.push_back({"Settings", "settings", "", false, false, [this, m] { edit(m); }});
    else if (l.running) {
        i.push_back({"Restart…", "restart", "", false, false, [this, m] { switchOff(m, true); }});
        i.push_back({"Settings", "settings", "for the next start", false, false, [this, m] { edit(m); }});
    }
    else if (saves(m.id).away) i.push_back({"Start fresh…", "power", "", false, false, [this, m] { startFresh(m); }});
    else {
        i.push_back({"Start in full screen", "play", "", false, false, [this, m] { start(m, {"--fullscreen"}); }});
        if (m.config.kernel.empty()) i.push_back({"Start the version before", "back", "", false, false, [this, m] { start(m, {"--previous"}); }});
        if (m.engine != SavedMachine::Engine::Qemu && qemuInstalled()) i.push_back({"Start with QEMU", "cpu", "", false, false, [this, m] { start(m, {"--engine", "qemu"}); }});
        i.push_back({});
        i.push_back({"Make a copy…", "file", "", false, false, [this, m] { copy(m, false); }});
        i.push_back({"Make a template…", "laptop", "", false, false, [this, m] { copy(m, true); }});
    }
    i.push_back({});
    if (!m.isTemplate) i.push_back({"Developer tools", "terminal", "", false, false, [this, m] { auto *w = new DevWindow(store_, m); w->setAttribute(Qt::WA_DeleteOnClose); w->show(); }});
    i.push_back({"Open its folder", "folder", "", false, false, [this, m] { QDesktopServices::openUrl(QUrl::fromLocalFile(q(store_.home(m)))); }});
    if (!l.running) { i.push_back({}); i.push_back({"Delete…", "trash", "", true, false, [this, m] { trash(m); }}); }
    showMenu(anchor, i, true);
}

void Library::problem(const QString &title, const std::string &why, const SavedMachine *offerQemu)
{
    auto *s = new Sheet(this, title, q(why));
    if (offerQemu) s->add("Try with QEMU", Button::Quiet, [this, m = *offerQemu] { start(m, {"--engine", "qemu"}, true); });
    s->add("Close", Button::Primary);
    s->open();
}
