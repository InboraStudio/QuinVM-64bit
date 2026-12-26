#include "develop.h"
#include "../engine/control.h"
#include "../engine/os.h"
#include "../engine/pc.h"
#include "../machines/launch.h"
#include <QFile>
#include <QKeyEvent>
#include <QPainterPath>
#include <QPlainTextEdit>
#include <QScrollBar>
#include <QStandardPaths>
#include <QSyntaxHighlighter>
#include <QTextBlock>
#include <cmath>
#include <deque>

using namespace qv;
using namespace kit;

static QString q(const std::string &s) { return QString::fromStdString(s); }

// ── the log ─────────────────────────────────────────────────────────────────

class Paints final : public QSyntaxHighlighter {
public:
    explicit Paints(QTextDocument *d) : QSyntaxHighlighter(d) {}
    QString find;
private:
    void highlightBlock(const QString &t) override
    {
        const Colors &c = colors();
        LogKind k = logKind(t.toStdString());
        QTextCharFormat f;
        f.setForeground(k == LogKind::Problem ? c.danger : k == LogKind::Ours ? c.text : c.dark ? QColor("#c4c4c9") : QColor("#48484c"));
        if (k == LogKind::Ours || (k == LogKind::Problem && t.startsWith("[QuinVM]"))) f.setFontWeight(QFont::DemiBold);
        setFormat(0, static_cast<int>(t.size()), f);
        f.setBackground(c.dark ? QColor("#4a4a52") : QColor("#dcdce0"));
        if (!find.isEmpty()) for (qsizetype i = 0; (i = t.indexOf(find, i, Qt::CaseInsensitive)) >= 0; i += find.size()) setFormat(static_cast<int>(i), static_cast<int>(find.size()), f);
    }
};

// Follows a file that grows, and shows the lines of it that are wanted. It stays at the end unless one scrolls up.
class LogView final : public QWidget {
public:
    LogView(const QString &file, const QString &empty) : file_(file), empty_(empty), text_(new QPlainTextEdit(this)), end_(new Button("Newest", Button::Quiet, "down", this))
    {
        text_->setReadOnly(true);
        text_->setFrameShape(QFrame::NoFrame);
        text_->setLineWrapMode(QPlainTextEdit::NoWrap);
        text_->setUndoRedoEnabled(false);
        text_->setMaximumBlockCount(kMost);
        text_->document()->setDocumentMargin(12);
        QFont f("monospace");
        f.setStyleHint(QFont::Monospace);
        f.setPixelSize(12);
        text_->setFont(f);
        const Colors &c = colors();
        QString knob = c.dark ? "#4a4a50" : "#c4c4c8";
        text_->setStyleSheet(QString("QPlainTextEdit { background: transparent; color: %1; }"
            "QScrollBar { background: transparent; } QScrollBar:vertical { width: 10px; } QScrollBar:horizontal { height: 10px; }"
            "QScrollBar::handle { background: %2; border-radius: 3px; margin: 2px; min-height: 28px; min-width: 28px; } QScrollBar::add-line, QScrollBar::sub-line { width: 0; height: 0; }"
            "QScrollBar::add-page, QScrollBar::sub-page, QAbstractScrollArea::corner { background: transparent; }").arg(c.text.name(), knob));
        paints_ = new Paints(text_->document());
        end_->hide();
        connect(end_, &QAbstractButton::clicked, this, [this] { toEnd(); });
        connect(text_->verticalScrollBar(), &QScrollBar::valueChanged, this, [this] { end_->setVisible(!atEnd()); });
        connect(&timer_, &QTimer::timeout, this, [this] { read(); });
        timer_.start(200);
        read();
    }
    void show(const QString &find, bool problems)
    {
        find_ = find;
        problems_ = problems;
        paints_->find = find;
        text_->clear();
        QString all;
        for (auto &l : lines_) if (wanted(l)) all += l + '\n';
        add(all);
        toEnd();
        update();
    }
private:
    static constexpr int kMost = 50000;
    bool atEnd() const { auto *b = text_->verticalScrollBar(); return b->value() >= b->maximum() - 2; }
    void toEnd() { text_->verticalScrollBar()->setValue(text_->verticalScrollBar()->maximum()); }
    bool wanted(const QString &l) const
    {
        return (find_.isEmpty() || l.contains(find_, Qt::CaseInsensitive)) && (!problems_ || logKind(l.toStdString()) == LogKind::Problem);
    }
    void add(QString t)
    {
        if (t.isEmpty()) return;
        t.chop(1);
        text_->appendPlainText(t);
    }
    void read()
    {
        QFile f(file_);
        uint64_t which = fileNumber(file_.toStdString());
        if (!which || !f.open(QIODevice::ReadOnly)) return;
        if (which != which_ || f.size() < from_) { from_ = 0; rest_.clear(); lines_.clear(); text_->clear(); which_ = which; }      // a new start and a new build make a new file
        if (f.size() == from_) return;
        if (from_ == 0 && f.size() > kFirst) from_ = f.size() - kFirst;
        f.seek(from_);
        QByteArray b = f.readAll();
        from_ += b.size();
        rest_ += b;
        qsizetype last = rest_.lastIndexOf('\n');
        if (last < 0) return;
        QString all;
        for (QString l : QString::fromUtf8(rest_.left(last)).split('\n')) {
            l.remove('\r');
            for (QChar &c : l) if (c < QChar(32) && c != QChar('\t')) c = QChar(0xFFFD);
            if (wanted(l)) all += l + '\n';
            lines_.push_back(std::move(l));
        }
        rest_.remove(0, last + 1);
        while (lines_.size() > static_cast<size_t>(kMost)) lines_.pop_front();
        bool end = atEnd();
        add(all);
        if (end) toEnd(); else end_->show();
        update();
    }
    void resizeEvent(QResizeEvent *) override
    {
        bool end = atEnd();
        text_->setGeometry(rect().adjusted(1, 1, -1, -1));
        end_->setGeometry(QRect(QPoint((width() - end_->sizeHint().width()) / 2, height() - 46), end_->sizeHint()));
        if (end) toEnd();
    }
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(QPen(colors().line, 1));
        p.setBrush(colors().card);
        p.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 9, 9);
        if (!text_->document()->isEmpty()) return;
        p.setFont(textFont(13));
        p.setPen(colors().dim);
        p.drawText(rect(), Qt::AlignCenter, lines_.empty() ? empty_ : problems_ && find_.isEmpty() ? "No problems so far" : "No line has this");
    }
    static constexpr qint64 kFirst = 8 << 20;          // of a very long log only the end is read
    QString file_, empty_, find_;
    QPlainTextEdit *text_;
    Button *end_;
    Paints *paints_;
    QTimer timer_;
    QByteArray rest_;
    uint64_t which_ = 0;
    qint64 from_ = 0;
    std::deque<QString> lines_;
    bool problems_ = false;
};

// ── graphs ──────────────────────────────────────────────────────────────────

// The last two minutes of one figure, or of two of the same kind. The newest is on the right.
class Graph final : public QWidget {
public:
    static constexpr int kPoints = 120;
    using Say = QString (*)(double);
    // least: the scale never ends below this, so that nothing much does not look like a lot
    Graph(const QString &title, const QStringList &names, Say say, double least, std::vector<Graph *> &all) : title_(title), names_(names), say_(say), least_(least), all_(all)
    {
        setMouseTracking(true);
        setMinimumSize(220, 120);
        setAccessibleName(title);
    }
    void add(double a, double b, bool known)
    {
        points_.push_back({{a, b}, known});
        if (points_.size() > static_cast<size_t>(kPoints)) points_.pop_front();
        update();
    }
private:
    struct Point { double v[2]; bool known; };
    QRectF plot() const { return QRectF(rect()).adjusted(14, 58, -14, -14); }
    void mouseMoveEvent(QMouseEvent *e) override
    {
        QRectF r = plot();
        int at = static_cast<int>(std::lround((r.right() - e->position().x()) / r.width() * (kPoints - 1)));
        for (auto *g : all_) { g->at_ = std::clamp(at, 0, kPoints - 1); g->update(); }     // the same moment in all of them
    }
    void leaveEvent(QEvent *) override { for (auto *g : all_) { g->at_ = -1; g->update(); } }
    const Point *ago(int n) const { return n >= 0 && static_cast<size_t>(n) < points_.size() ? &points_[points_.size() - 1 - static_cast<size_t>(n)] : nullptr; }
    void paintEvent(QPaintEvent *) override
    {
        const Colors &c = colors();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(QPen(c.line, 1));
        p.setBrush(c.card);
        p.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 9, 9);
        const QColor ink[2] = {c.text, c.dark ? QColor("#85858c") : QColor("#8a8a90")};
        double top = least_;
        for (auto &x : points_) if (x.known) top = std::max({top, x.v[0], names_.size() > 1 ? x.v[1] : 0});
        double unit = std::pow(10, std::floor(std::log10(top)));
        for (double k : {1.0, 2.0, 5.0, 10.0}) if (k * unit >= top * 0.999) { top = k * unit; break; }

        QFont small = textFont(12), bold = textFont(13, QFont::Medium);
        p.setFont(bold);
        p.setPen(c.text);
        p.drawText(QPointF(14, 24), title_);
        p.setFont(small);
        p.setPen(c.dim);
        QFontMetrics fm(small);
        auto right = [&](const QString &t, qreal y) { p.drawText(QPointF(width() - 14 - fm.horizontalAdvance(t), y), t); };
        right(say_(top), 46);                          // where the upper line is
        if (at_ >= 0) right(at_ == 0 ? "now" : QString("%1 s ago").arg(at_), 24);
        // What it is now, or was at the pointer; for two lines this also says which is which.
        QPen dash(ink[1], 2);
        dash.setCapStyle(Qt::FlatCap);
        dash.setDashPattern({3, 2});
        const Point *now = ago(std::max(at_, 0));
        qreal x = 14;
        for (int i = 0; i < names_.size(); i++) {
            if (names_.size() > 1) {
                p.setPen(i ? dash : QPen(ink[0], 2, Qt::SolidLine, Qt::FlatCap));
                p.drawLine(QPointF(x, 42), QPointF(x + 16, 42));
                x += 22;
            }
            QString t = (names_[i].isEmpty() ? "" : names_[i] + " ") + (now && now->known ? say_(now->v[i]) : QString("–"));
            p.setPen(c.text);
            p.drawText(QPointF(x, 46), t);
            x += fm.horizontalAdvance(t) + 14;
        }

        QRectF r = plot();
        p.setPen(QPen(c.line, 1));
        for (double f : {0.0, 0.5, 1.0}) { qreal y = std::round(r.bottom() - r.height() * f) + 0.5; p.drawLine(QPointF(r.left(), y), QPointF(r.right(), y)); }
        auto place = [&](int back, double v) { return QPointF(r.right() - r.width() * back / (kPoints - 1), r.bottom() - r.height() * std::min(v / top, 1.0)); };
        for (int i = static_cast<int>(names_.size()) - 1; i >= 0; i--) {
            QPainterPath line, area;
            QPointF from, to;
            bool on = false;
            auto end = [&] { if (on && from == to) { p.setPen(Qt::NoPen); p.setBrush(ink[i]); p.drawEllipse(to, 1.5, 1.5); }       // alone between gaps
                             if (on && !i) { QPainterPath a = area; a.lineTo(to.x(), r.bottom()); a.lineTo(from.x(), r.bottom()); QColor f = ink[0]; f.setAlphaF(0.07f); p.fillPath(a, f); } on = false; };
            for (int back = static_cast<int>(points_.size()) - 1; back >= 0; back--) {
                const Point *v = ago(back);
                if (!v->known) { end(); continue; }
                to = place(back, v->v[i]);
                if (!on) { line.moveTo(to); area = {}; area.moveTo(to); from = to; on = true; } else { line.lineTo(to); area.lineTo(to); }
            }
            end();
            p.setPen(i ? dash : QPen(ink[0], 2, Qt::SolidLine, Qt::FlatCap, Qt::RoundJoin));
            p.setBrush(Qt::NoBrush);
            p.drawPath(line);
        }
        if (at_ < 0) return;
        qreal px = place(at_, 0).x();
        p.setPen(QPen(c.dim, 1));
        p.drawLine(QPointF(px, r.top()), QPointF(px, r.bottom()));
        if (now && now->known && at_ < static_cast<int>(points_.size()))
            for (int i = 0; i < names_.size(); i++) { p.setPen(QPen(c.card, 2)); p.setBrush(ink[i]); p.drawEllipse(place(at_, now->v[i]), 5, 5); }
    }
    QString title_;
    QStringList names_;
    Say say_;
    double least_;
    std::vector<Graph *> &all_;
    std::deque<Point> points_;
    int at_ = -1;
};

// ── the window ──────────────────────────────────────────────────────────────

DevWindow::DevWindow(const Store &store, const SavedMachine &m) : store_(store), m_(m)
{
    setWindowTitle(q(m.name) + ": developer tools");
    setMinimumSize(720, 480);
    resize(980, 660);
    auto *all = new QVBoxLayout(this);
    all->setContentsMargins(0, 0, 0, 0);
    all->setSpacing(0);
    state_ = label("", 13, true);
    all->addWidget(titleBar({label(QFontMetrics(textFont(14, QFont::DemiBold)).elidedText(q(m.name), Qt::ElideRight, 360), 14, false, QFont::DemiBold), state_}));

    auto *row = new QHBoxLayout;
    row->setContentsMargins(18, 4, 18, 12);
    row->setSpacing(8);
    tabs_ = new Segments({"Log", "Graphs", "Build"}, 0, "Page");
    tabs_->changed = [this](int i) { openPage(i); };
    row->addWidget(tabs_);
    row->addStretch();
    gdbButton_ = new Button("Open gdb", Button::Quiet, "terminal");
    gdbButton_->setToolTip("Stops the kernel in gdb, in a terminal. It runs on when gdb is left");
    connect(gdbButton_, &QAbstractButton::clicked, this, [this] { gdb(); });
    row->addWidget(gdbButton_);
    buildButton_ = new Button("Rebuild and restart", Button::Primary, "restart");
    connect(buildButton_, &QAbstractButton::clicked, this, [this] { build(); });
    row->addWidget(buildButton_);
    all->addLayout(row);

    auto page = [this](QVBoxLayout *&v) { auto *w = new QWidget; v = new QVBoxLayout(w); v->setContentsMargins(18, 0, 18, 18); v->setSpacing(10); pages_->addWidget(w); };
    pages_ = new QStackedLayout;
    all->addLayout(pages_, 1);
    QVBoxLayout *v;
    page(v);
    auto *tools = new QHBoxLayout;
    tools->setSpacing(8);
    filter_ = field("", "Filter", 280);
    filter_->setPlaceholderText("Filter");
    filter_->setClearButtonEnabled(false);
    auto *which = new Segments({"Everything", "Problems"}, 0, "Which lines");
    log_ = new LogView(q(store.logFile(m.id)), "This machine has not run yet");
    auto show = [this, which] { log_->show(filter_->text().trimmed(), which->index() == 1); };
    connect(filter_, &QLineEdit::textChanged, this, show);
    which->changed = [show](int) { show(); };
    tools->addWidget(filter_);
    tools->addWidget(which);
    tools->addStretch();
    v->addLayout(tools);
    v->addWidget(log_, 1);

    page(v);
    graphNote_ = label("", 13, true);
    v->addWidget(graphNote_);
    auto ms = [](double x) { return x < 0.05 ? QString("0 ms") : QString("%1 ms").arg(x, 0, 'f', x < 10 ? 1 : 0); };
    auto count = [](double x) { return x < 10000 ? QString::number(std::lround(x)) : QString("%1 k").arg(x / 1000, 0, 'f', 0); };
    auto percent = [](double x) { return QString("%1%").arg(std::lround(x)); };
    auto bytes = [](double x) { return q(perSecond(x)); };
    graphs_ = {new Graph("Time between frames", {"longest", "usual"}, ms, 20, graphs_), new Graph("Frames per second", {""}, count, 60, graphs_),
               new Graph("Processor, 100% is one core", {""}, percent, 100, graphs_), new Graph("Exits to QuinVM per second", {""}, count, 1000, graphs_),
               new Graph("Disk", {"read", "written"}, bytes, 1e6, graphs_), new Graph("Network", {"received", "sent"}, bytes, 1e5, graphs_)};
    for (size_t i = 0; i < graphs_.size(); i += 2) {
        auto *pair = new QHBoxLayout;
        pair->setSpacing(10);
        pair->addWidget(graphs_[i], 1);
        pair->addWidget(graphs_[i + 1], 1);
        v->addLayout(pair, 1);
    }

    page(v);
    BuildPlan plan;
    std::string err;
    bool can = buildPlan(m, plan, err);
    buildNote_ = label(can ? QFontMetrics(textFont(13)).elidedText(q(plan.command + ", in " + plan.folder), Qt::ElideMiddle, 900) : q(err), 13, true);
    buildNote_->setWordWrap(!can);
    v->addWidget(buildNote_);
    buildLog_ = new LogView(q(buildLog(store, m)), can ? "Not built from here yet" : "");
    v->addWidget(buildLog_, 1);
    buildButton_->setEnabled(can);

    watcher_ = std::thread([this] { watch(); });
    setFocusPolicy(Qt::StrongFocus);
    setFocus();
}

DevWindow::~DevWindow()
{
    { std::lock_guard g(lock_); quit_ = true; }
    wake_.notify_all();
    watcher_.join();
    if (building1_) { building1_->disconnect(); building1_->setParent(nullptr); }      // the build goes on, and so does the restart
}

void DevWindow::openPage(int i) { pages_->setCurrentIndex(i); }

void DevWindow::watch()
{
    Figures had;
    bool have = false;
    std::unique_lock g(lock_);
    while (!quit_) {
        g.unlock();
        Figures f;
        std::string err, r;
        bool ok = askFigures(m_.id, f, err), on = ok || ControlServer::ask(ControlServer::pathFor(m_.id), "status", r, 800), busy = building(store_, m_);
        Rates rates;
        if (ok && have) rates = between(had, f);
        had = f;
        have = ok;
        g.lock();
        if (quit_) return;
        QMetaObject::invokeMethod(this, [=, this] { news(on, busy, err, rates); }, Qt::QueuedConnection);
        wake_.wait_for(g, std::chrono::seconds(1));
    }
}

void DevWindow::news(bool on, bool busy, const std::string &why, const Rates &r)
{
    if (dark_ != colors().dark && !building1_) {       // the desktop went from light to dark: the same window again, in the other colours
        auto *w = new DevWindow(store_, m_);
        w->setAttribute(Qt::WA_DeleteOnClose);
        w->resize(size());
        w->tabs_->setIndex(tabs_->index());
        w->openPage(tabs_->index());
        w->show();
        dark_ = colors().dark;
        close();
        return;
    }
    on_ = on;
    building_ = busy || (building1_ && building1_->state() != QProcess::NotRunning);
    state_->setText(building_ ? "Building" : on ? "Running" : "Off");
    bool mine = building1_ && building1_->state() != QProcess::NotRunning;
    QString text = mine ? "Stop building" : on ? "Rebuild and restart" : "Build and start";
    if (buildButton_->text() != text) { buildButton_->setText(text); buildButton_->setIconName(mine ? "close" : on ? "restart" : "play"); }
    BuildPlan plan;
    std::string err;
    buildButton_->setEnabled(mine || (!building_ && buildPlan(m_, plan, err)));
    gdbButton_->setEnabled(on);
    graphNote_->setText(!on ? "The machine is off" : r.seconds <= 0 && why.empty() ? "Measuring" : why.empty() ? "The last two minutes" : q(why));
    bool k = r.seconds > 0;
    graphs_[0]->add(r.longest, r.usual, k && r.longest > 0);
    graphs_[1]->add(r.frames, 0, k);
    graphs_[2]->add(r.processor * 100, 0, k);
    graphs_[3]->add(r.exits, 0, k);
    graphs_[4]->add(r.read, r.written, k);
    graphs_[5]->add(r.received, r.sent, k);
}

void DevWindow::build()
{
    if (building1_ && building1_->state() != QProcess::NotRunning) { building1_->terminate(); return; }
    building1_ = new QProcess(this);
    connect(building1_, &QProcess::finished, building1_, &QObject::deleteLater);
    connect(building1_, &QProcess::finished, this, [this] { wake_.notify_all(); });
    building1_->start(q(selfPath()), {"rebuild", q(m_.id), "--quiet"});
    tabs_->setIndex(2);
    openPage(2);
    wake_.notify_all();
}

void DevWindow::gdb()
{
#ifdef _WIN32
    if (QProcess::startDetached("cmd.exe", {"/k", QCoreApplication::applicationDirPath() + "/quinvm.com", "gdb", q(m_.id)})) return;
#else
    // Stays open when gdb could not start, so that one can read why.
    QStringList run{"/bin/sh", "-c", "\"$0\" gdb \"$1\" || { echo; echo 'Press Enter to close this.'; read _; }", q(selfPath()), q(m_.id)};
    struct { const char *name, *before; } all[] = {{"x-terminal-emulator", "-e"}, {"gnome-terminal", "--"}, {"ptyxis", "--"}, {"konsole", "-e"}, {"xterm", "-e"}};
    for (auto &t : all)
        if (QString path = QStandardPaths::findExecutable(t.name); !path.isEmpty()) {
            if (QProcess::startDetached(path, QStringList{t.before} + run)) return;
        }
#endif
    auto *s = new Sheet(this, "No terminal was found", "Type this in one:\n\nquinvm gdb " + q(m_.id));
    s->add("Close", Button::Primary);
    s->open();
}

void DevWindow::keyPressEvent(QKeyEvent *e)
{
    bool ctrl = e->modifiers() == Qt::ControlModifier;
    if (ctrl && (e->key() == Qt::Key_W || e->key() == Qt::Key_Q)) close();
    else if (ctrl && e->key() == Qt::Key_F) { tabs_->setIndex(0); openPage(0); filter_->setFocus(); filter_->selectAll(); }
    else if (e->key() == Qt::Key_Escape && filter_->hasFocus()) { if (filter_->text().isEmpty()) setFocus(); else filter_->clear(); }
    else if (e->key() == Qt::Key_F5 && buildButton_->isEnabled() && !building_) build();
    else QWidget::keyPressEvent(e);
}
