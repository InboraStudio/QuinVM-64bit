#include "kit.h"
#include <QApplication>
#ifdef _WIN32
#include <QSettings>
#else
#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusReply>
#include <QDBusVariant>
#endif
#include <QKeyEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPixmapCache>
#include <QPointer>
#include <QTimer>
#include <QWindow>
#include <cmath>

namespace kit {
namespace {

constexpr int kEdge = 6, kRound = 12;

Colors make(bool dark)
{
    if (dark) return {true, "#1b1b1d", "#151517", "#222225", "#2a2a2e", "#323237", QColor(255, 255, 255, 24), "#f2f2f3", "#9b9ba1",
                      "#37373d", "#424249", "#ffffff", "#505058", "#f2f2f3", "#1b1b1d", "#ff8078"};
    return {false, "#ffffff", "#f6f6f7", "#fafafa", "#eeeeef", "#e4e4e6", QColor(0, 0, 0, 26), "#1d1d1f", "#6e6e73",
            "#1d1d1f", "#38383b", "#ffffff", "#1d1d1f", "#1d1d1f", "#ffffff", "#c4271d"};
}
Colors g_colors = make(true);

QColor mix(const QColor &a, const QColor &b, qreal t)
{
    return QColor::fromRgbF(static_cast<float>(a.redF() + (b.redF() - a.redF()) * t), static_cast<float>(a.greenF() + (b.greenF() - a.greenF()) * t),
                            static_cast<float>(a.blueF() + (b.blueF() - a.blueF()) * t), static_cast<float>(a.alphaF() + (b.alphaF() - a.alphaF()) * t));
}

void box(QPainter &p, QRectF r, qreal radius, const QColor &fill, const QColor &line)
{
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(line.alpha() ? QPen(line, 1) : QPen(Qt::NoPen));
    p.setBrush(fill);
    p.drawRoundedRect(r.adjusted(0.5, 0.5, -0.5, -0.5), radius, radius);
}

void focusRing(QPainter &p, const QWidget *w, QRectF r, qreal radius)
{
    if (!w->hasFocus() || !w->window()->testAttribute(Qt::WA_KeyboardFocusChange)) return;       // only for those who use Tab
    p.setPen(QPen(g_colors.text, 1.5));
    p.setBrush(Qt::NoBrush);
    p.drawRoundedRect(r.adjusted(1, 1, -1, -1), radius, radius);
}

bool desktopIsDark()
{
    if (QByteArray look = qgetenv("QUINVM_LOOK"); !look.isEmpty()) return look == "dark";
#ifdef _WIN32
    return !QSettings("HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", QSettings::NativeFormat).value("AppsUseLightTheme", 1).toInt();
#else
    QDBusInterface s("org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop", "org.freedesktop.portal.Settings");
    s.setTimeout(500);
    QDBusReply<QVariant> r = s.call("Read", "org.freedesktop.appearance", "color-scheme");
    if (!r.isValid()) return qApp->palette().window().color().lightness() < 128;
    QVariant v = r.value();
    while (v.canConvert<QDBusVariant>()) v = v.value<QDBusVariant>().variant();
    return v.toUInt() == 1;
#endif
}

// Close, maximise, minimise. The desktop's own look differs per system, so these are plain lines.
class WindowButton final : public QAbstractButton {
public:
    explicit WindowButton(int kind, const QString &name) : kind_(kind), hover_(this) { setFixedSize(28, 28); setAccessibleName(name); setFocusPolicy(Qt::NoFocus); }
private:
    void enterEvent(QEnterEvent *) override { hover_.to(true); }
    void leaveEvent(QEvent *) override { hover_.to(false); }
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        QColor f = isDown() ? colors().press : colors().hover;
        f.setAlphaF(static_cast<float>(hover_.value()));
        p.setPen(Qt::NoPen);
        p.setBrush(f);
        p.drawEllipse(rect().adjusted(1, 1, -1, -1));
        if (kind_ == 0) { p.drawPixmap(9, 9, glyph("close", 10, colors().text, devicePixelRatio())); return; }
        p.setPen(QPen(colors().text, 1.3));
        p.setBrush(Qt::NoBrush);
        if (kind_ == 1) p.drawRoundedRect(QRectF(9.5, 9.5, 9, 9), 1.5, 1.5);
        else p.drawLine(QPointF(9.5, 14), QPointF(18.5, 14));
    }
    int kind_;
    Fade hover_;
};

class DragBar final : public QWidget {
public:
    using QWidget::QWidget;
private:
    void mousePressEvent(QMouseEvent *e) override { if (e->button() == Qt::LeftButton) down_ = true; }
    void mouseReleaseEvent(QMouseEvent *) override { down_ = false; }
    void mouseMoveEvent(QMouseEvent *) override { if (down_) { down_ = false; window()->windowHandle()->startSystemMove(); } }
    void mouseDoubleClickEvent(QMouseEvent *) override { if (window()->isMaximized()) window()->showNormal(); else window()->showMaximized(); }
    bool down_ = false;
};

} // namespace

const Colors &colors() { return g_colors; }

void followDesktop(std::function<void()> changed)
{
    auto apply = [] {
        g_colors = make(desktopIsDark());
        QPalette p;
        const Colors &c = g_colors;
        p.setColor(QPalette::Window, c.window);
        p.setColor(QPalette::WindowText, c.text);
        p.setColor(QPalette::Base, c.card);
        p.setColor(QPalette::Text, c.text);
        p.setColor(QPalette::Button, c.card);
        p.setColor(QPalette::ButtonText, c.text);
        p.setColor(QPalette::PlaceholderText, c.dim);
        p.setColor(QPalette::Highlight, c.dark ? QColor("#55555c") : QColor("#d2d2d6"));
        p.setColor(QPalette::HighlightedText, c.text);
        QApplication::setPalette(p);
    };
    apply();
    if (!changed) return;
    // The portal's signal needs a slot; asking again every few seconds needs none, and costs nothing one could measure.
    auto *t = new QTimer(qApp);
    QObject::connect(t, &QTimer::timeout, qApp, [apply, changed] {
        if (QApplication::applicationState() != Qt::ApplicationActive) return;
        bool was = g_colors.dark;
        if (desktopIsDark() != was) { apply(); changed(); }
    });
    t->start(3000);
}

QPixmap glyph(const QString &name, int px, const QColor &c, qreal dpr)
{
    QString key = QString("%1-%2-%3-%4").arg(name).arg(px).arg(c.name(QColor::HexArgb)).arg(dpr);
    QPixmap out;
    if (QPixmapCache::find(key, &out)) return out;
    int n = static_cast<int>(std::lround(px * dpr));
    QImage img = QImage(":/icons/" + name + ".png").convertToFormat(QImage::Format_ARGB32_Premultiplied).scaled(n, n, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    QPainter p(&img);
    p.setCompositionMode(QPainter::CompositionMode_SourceIn);       // the shape is in the alpha, the colour is ours
    p.fillRect(img.rect(), c);
    p.end();
    out = QPixmap::fromImage(img);
    out.setDevicePixelRatio(dpr);
    QPixmapCache::insert(key, out);
    return out;
}

QFont textFont(int px, int weight)
{
    QFont f = QApplication::font();
    f.setPixelSize(px);
    f.setWeight(static_cast<QFont::Weight>(weight));
    return f;
}

Fade::Fade(QWidget *w, int ms)
{
    a_.setDuration(ms);
    a_.setEasingCurve(QEasingCurve::OutCubic);
    QObject::connect(&a_, &QVariantAnimation::valueChanged, w, [this, w](const QVariant &v) { v_ = v.toReal(); w->update(); });
}
void Fade::to(bool on) { a_.stop(); a_.setStartValue(v_); a_.setEndValue(on ? 1.0 : 0.0); a_.start(); }
void Fade::jump(bool on) { a_.stop(); v_ = on; }

// ── button ──────────────────────────────────────────────────────────────────

Button::Button(const QString &text, Kind k, const QString &icon, QWidget *parent) : QAbstractButton(parent), kind_(k), icon_(icon), hover_(this)
{
    setText(text);
    setFont(textFont(13, k == Primary ? QFont::DemiBold : QFont::Medium));
    setFocusPolicy(Qt::TabFocus);
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
}

QSize Button::sizeHint() const
{
    if (text().isEmpty()) return {height_, height_};
    return {QFontMetrics(font()).horizontalAdvance(text()) + 26 + (icon_.isEmpty() ? 0 : 20) + (arrow_ ? 15 : 0), height_};
}

void Button::keyPressEvent(QKeyEvent *e)
{
    if (e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter) { animateClick(); return; }
    QAbstractButton::keyPressEvent(e);
}

void Button::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    const Colors &c = colors();
    if (!isEnabled()) p.setOpacity(0.4);
    qreal h = isEnabled() ? hover_.value() : 0;
    QColor ink = c.text;
    if (kind_ == Primary) { box(p, rect(), 7, mix(c.button, c.buttonHover, isDown() ? 0 : h), c.buttonLine); ink = c.buttonText; }
    else if (kind_ == Quiet) box(p, rect(), 7, isDown() ? c.press : mix(c.card, c.hover, h), c.line);
    else {
        QColor f = isDown() ? c.press : c.hover;
        if (!isDown()) f.setAlphaF(static_cast<float>(f.alphaF() * h));
        box(p, rect(), 7, f, Qt::transparent);
    }
    if (danger_) ink = kind_ == Primary ? c.buttonText : c.danger;
    QFontMetrics m(font());
    int w = m.horizontalAdvance(text()) + (icon_.isEmpty() || text().isEmpty() ? 0 : 20) + (arrow_ ? 15 : 0);
    int x = (width() - w) / 2;
    if (!icon_.isEmpty()) {
        if (text().isEmpty()) x = (width() - 14) / 2;
        p.drawPixmap(x, (height() - 14) / 2, glyph(icon_, 14, ink, devicePixelRatio()));
        x += 20;
    }
    p.setPen(ink);
    p.setFont(font());
    // Centred on the capital letters: centring on the line leaves the text too high.
    p.drawText(x, (height() + m.capHeight()) / 2, text());
    if (arrow_) p.drawPixmap(x + m.horizontalAdvance(text()) + 6, (height() - 9) / 2, glyph("down", 9, ink, devicePixelRatio()));
    focusRing(p, this, rect(), 7);
}

// ── toggle, slider, segments ────────────────────────────────────────────────

Toggle::Toggle(bool on, const QString &name, QWidget *parent) : QAbstractButton(parent), on_(this, 150)
{
    setCheckable(true);
    setChecked(on);
    on_.jump(on);
    setAccessibleName(name);
    setFocusPolicy(Qt::TabFocus);
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    connect(this, &QAbstractButton::toggled, this, [this](bool b) { on_.to(b); });
}

void Toggle::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    const Colors &c = colors();
    if (!isEnabled()) p.setOpacity(0.4);
    qreal v = on_.value();
    box(p, QRectF(0, 0, 40, 24), 11.5, mix(c.dark ? QColor("#3a3a3f") : QColor("#d9d9dc"), c.on, v), Qt::transparent);
    p.setPen(QPen(QColor(0, 0, 0, 30), 1));
    p.setBrush(mix(QColor("#ffffff"), c.onKnob, v));
    p.drawEllipse(QRectF(2.5 + 16 * v, 2.5, 19, 19));
    focusRing(p, this, QRectF(0, 0, 40, 24), 12);
}

Slider::Slider(int min, int max, int step, int value, const QString &name, QWidget *parent) : QAbstractSlider(parent)
{
    setRange(min, max);
    setSingleStep(step);
    setPageStep(step * 4);
    setValue(value);
    setAccessibleName(name);
    setFocusPolicy(Qt::TabFocus);
    setFixedSize(sizeHint());
    connect(this, &QAbstractSlider::valueChanged, this, [this] { update(); });
}

void Slider::wheelEvent(QWheelEvent *e) { e->ignore(); }

void Slider::drag(QMouseEvent *e)
{
    double t = std::clamp((e->position().x() - 9) / (width() - 18), 0.0, 1.0);
    setValue(minimum() + static_cast<int>(std::lround(t * (maximum() - minimum()) / singleStep())) * singleStep());
}

void Slider::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    const Colors &c = colors();
    qreal t = maximum() > minimum() ? static_cast<qreal>(value() - minimum()) / (maximum() - minimum()) : 0, x = 9 + t * (width() - 18), y = height() / 2.0;
    box(p, QRectF(0, y - 2.5, width(), 5), 2.5, c.dark ? QColor("#3a3a3f") : QColor("#dedee1"), Qt::transparent);
    box(p, QRectF(0, y - 2.5, x, 5), 2.5, c.on, Qt::transparent);
    p.setPen(QPen(QColor(0, 0, 0, c.dark ? 90 : 45), 1));
    p.setBrush(Qt::white);
    p.drawEllipse(QPointF(x, y), 8.5, 8.5);
    if (hasFocus() && window()->testAttribute(Qt::WA_KeyboardFocusChange)) { p.setPen(QPen(c.text, 1.5)); p.setBrush(Qt::NoBrush); p.drawEllipse(QPointF(x, y), 10.5, 10.5); }
}

Segments::Segments(const QStringList &items, int at, const QString &name, QWidget *parent) : QWidget(parent), items_(items), at_(at)
{
    setFont(textFont(13));
    setAccessibleName(name);
    setFocusPolicy(Qt::TabFocus);
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
}

QRect Segments::part(int i) const
{
    int x = 2;
    QFontMetrics m(textFont(13, QFont::Medium));
    for (int k = 0; k < items_.size(); k++) {
        int w = m.horizontalAdvance(items_[k]) + 24;
        if (k == i) return {x, 2, w, 26};
        x += w;
    }
    return {x, 2, 0, 26};
}
QSize Segments::sizeHint() const { return {part(static_cast<int>(items_.size())).x() + 2, 30}; }

void Segments::pick(int i)
{
    if (i < 0 || i >= items_.size() || i == at_) return;
    at_ = i;
    update();
    if (changed) changed(i);
}
void Segments::mousePressEvent(QMouseEvent *e) { for (int i = 0; i < items_.size(); i++) if (part(i).contains(e->pos())) pick(i); }
void Segments::keyPressEvent(QKeyEvent *e)
{
    if (e->key() == Qt::Key_Left) pick(at_ - 1);
    else if (e->key() == Qt::Key_Right) pick(at_ + 1);
    else QWidget::keyPressEvent(e);
}

void Segments::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    const Colors &c = colors();
    box(p, rect(), 8, c.dark ? QColor("#2a2a2e") : QColor("#ececee"), Qt::transparent);
    for (int i = 0; i < items_.size(); i++) {
        QRect r = part(i);
        if (i == at_) box(p, r, 6, c.on, Qt::transparent);
        QFont f = textFont(13, i == at_ ? QFont::Medium : QFont::Normal);
        p.setFont(f);
        p.setPen(i == at_ ? c.onKnob : c.text);
        QFontMetrics m(f);
        p.drawText(r.x() + (r.width() - m.horizontalAdvance(items_[i])) / 2, r.y() + (r.height() + m.capHeight()) / 2, items_[i]);
    }
    focusRing(p, this, rect(), 8);
}

// ── menus ───────────────────────────────────────────────────────────────────

namespace {
// Lies over the whole window, so a click anywhere else closes it and hits nothing.
class Menu final : public QWidget {
public:
    Menu(QWidget *anchor, std::vector<MenuItem> items, bool right) : QWidget(anchor->window()), items_(std::move(items)), back_(QApplication::focusWidget())
    {
        QFontMetrics m(textFont(13)), n(textFont(12));
        int w = 120, h = 10;
        for (auto &i : items_) {
            w = std::max(w, m.horizontalAdvance(i.text) + (i.note.isEmpty() ? 0 : n.horizontalAdvance(i.note) + 24) + 56);
            h += i.text.isEmpty() ? 9 : 30;
            if (i.checked) at_ = static_cast<int>(&i - items_.data());
        }
        setGeometry(parentWidget()->rect());
        QPoint o = anchor->mapTo(parentWidget(), QPoint(0, 0));
        w = std::max(w, right ? 0 : anchor->width());
        int x = right ? o.x() + anchor->width() - w : o.x(), y = o.y() + anchor->height() + 4;
        if (y + h > height() - 8) y = o.y() - h - 4;
        card_ = {std::clamp(x, 8, std::max(8, width() - w - 8)), std::max(8, y), w, h};
        setMouseTracking(true);
        setFocusPolicy(Qt::StrongFocus);
        parentWidget()->installEventFilter(this);
        show();
        raise();
        setFocus();
    }
private:
    QRect row(int i) const
    {
        int y = card_.y() + 5;
        for (int k = 0; k < i; k++) y += items_[static_cast<size_t>(k)].text.isEmpty() ? 9 : 30;
        return {card_.x() + 5, y, card_.width() - 10, items_[static_cast<size_t>(i)].text.isEmpty() ? 9 : 30};
    }
    int hit(QPoint p) const { for (int i = 0; i < static_cast<int>(items_.size()); i++) if (!items_[static_cast<size_t>(i)].text.isEmpty() && row(i).contains(p)) return i; return -1; }
    void finish(int i)
    {
        if (done_) return;
        done_ = true;
        auto act = i >= 0 ? items_[static_cast<size_t>(i)].act : nullptr;
        hide();
        deleteLater();
        if (back_) back_->setFocus();
        if (act) act();
    }
    bool eventFilter(QObject *, QEvent *e) override { if (e->type() == QEvent::Resize) finish(-1); return false; }
    void mouseMoveEvent(QMouseEvent *e) override { int h = hit(e->pos()); if (h != at_) { at_ = h; update(); } }
    void mousePressEvent(QMouseEvent *e) override { if (!card_.contains(e->pos())) finish(-1); }
    void mouseReleaseEvent(QMouseEvent *e) override { if (int h = hit(e->pos()); h >= 0) finish(h); }
    void focusOutEvent(QFocusEvent *e) override { if (e->reason() == Qt::ActiveWindowFocusReason) finish(-1); }
    void keyPressEvent(QKeyEvent *e) override
    {
        int n = static_cast<int>(items_.size()), d = e->key() == Qt::Key_Down ? 1 : e->key() == Qt::Key_Up ? -1 : 0;
        if (e->key() == Qt::Key_Escape) finish(-1);
        else if ((e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter || e->key() == Qt::Key_Space) && at_ >= 0) finish(at_);
        else if (d) { if (at_ < 0 && d < 0) at_ = 0; do at_ = (at_ + d + n) % n; while (items_[static_cast<size_t>(at_)].text.isEmpty()); update(); }
    }
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        const Colors &c = colors();
        for (int i = 3; i; i--) box(p, QRectF(card_).adjusted(-i, -i + 2, i, i + 2), 10 + i, QColor(0, 0, 0, c.dark ? 16 : 7), Qt::transparent);
        box(p, card_, 10, c.dark ? QColor("#29292d") : QColor("#ffffff"), c.dark ? QColor(255, 255, 255, 34) : QColor(0, 0, 0, 34));
        for (int i = 0; i < static_cast<int>(items_.size()); i++) {
            auto &it = items_[static_cast<size_t>(i)];
            QRect r = row(i);
            if (it.text.isEmpty()) { p.fillRect(QRect(r.x() + 8, r.y() + 4, r.width() - 16, 1), c.line); continue; }
            if (i == at_) box(p, r, 6, c.dark ? QColor("#3a3a40") : QColor("#ededef"), Qt::transparent);
            QColor ink = it.danger ? c.danger : c.text;
            QString ic = it.checked ? "check" : it.icon;
            if (!ic.isEmpty()) p.drawPixmap(r.x() + 9, r.y() + 8, glyph(ic, 14, ink, devicePixelRatio()));
            QFont f = textFont(13);
            QFontMetrics m(f);
            p.setFont(f);
            p.setPen(ink);
            p.drawText(r.x() + 32, r.y() + (r.height() + m.capHeight()) / 2, it.text);
            if (!it.note.isEmpty()) { p.setFont(textFont(12)); p.setPen(c.dim); p.drawText(r.adjusted(0, 0, -10, 0), Qt::AlignRight | Qt::AlignVCenter, it.note); }
        }
    }
    std::vector<MenuItem> items_;
    QPointer<QWidget> back_;
    QRect card_;
    int at_ = -1;
    bool done_ = false;
};
} // namespace

void showMenu(QWidget *anchor, const std::vector<MenuItem> &items, bool alignRight) { new Menu(anchor, items, alignRight); }

Select::Select(const QStringList &items, int at, const QString &name, QWidget *parent) : QAbstractButton(parent), items_(items), at_(at), hover_(this)
{
    setFont(textFont(13));
    setAccessibleName(name);
    setFocusPolicy(Qt::TabFocus);
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    connect(this, &QAbstractButton::clicked, this, [this] {
        std::vector<MenuItem> m;
        for (int i = 0; i < items_.size(); i++) m.push_back({items_[i], "", "", false, i == at_, [this, i] { setIndex(i); if (changed) changed(i); }});
        showMenu(this, m, true);
    });
}
QSize Select::sizeHint() const { return {QFontMetrics(font()).horizontalAdvance(items_.value(at_)) + 42, 30}; }
void Select::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    const Colors &c = colors();
    if (!isEnabled()) p.setOpacity(0.4);
    box(p, rect(), 7, mix(c.dark ? QColor("#2a2a2e") : QColor("#ffffff"), c.hover, hover_.value()), c.line);
    QFontMetrics m(font());
    p.setFont(font());
    p.setPen(c.text);
    p.drawText(12, (height() + m.capHeight()) / 2, items_.value(at_));
    p.drawPixmap(width() - 21, (height() - 9) / 2, glyph("down", 9, c.dim, devicePixelRatio()));
    focusRing(p, this, rect(), 7);
}

// ── text ────────────────────────────────────────────────────────────────────

QLabel *label(const QString &text, int px, bool dim, int weight)
{
    auto *l = new QLabel(text);
    l->setFont(textFont(px, weight));
    l->setTextFormat(Qt::PlainText);
    QPalette p = l->palette();
    p.setColor(QPalette::WindowText, dim ? colors().dim : colors().text);
    l->setPalette(p);
    return l;
}

QLineEdit *field(const QString &text, const QString &name, int width)
{
    const Colors &c = colors();
    auto *f = new QLineEdit(text);
    f->setFont(textFont(13));
    f->setAccessibleName(name);
    f->setFixedSize(width, 30);
    f->setStyleSheet(QString("QLineEdit { background: %1; border: 1px solid %2; border-radius: 7px; padding: 0 9px; color: %3; } QLineEdit:focus { border-color: %4; }")
        .arg(c.dark ? "#2a2a2e" : "#ffffff", c.dark ? "#3a3a3f" : "#dcdcdf", c.text.name(), c.dark ? "#77777f" : "#8a8a90"));
    return f;
}

// ── sheets ──────────────────────────────────────────────────────────────────

Sheet::Sheet(QWidget *window, const QString &title, const QString &text) : QWidget(window->window()), shown_(this, 140)
{
    card_ = new QWidget(this);
    auto *l = new QVBoxLayout(card_);
    l->setContentsMargins(22, 20, 22, 18);
    l->setSpacing(0);
    auto *t = label(title, 15, false, QFont::DemiBold);
    t->setWordWrap(true);
    l->addWidget(t);
    text_ = label(text, 13, true);
    text_->setWordWrap(true);
    text_->setFixedWidth(356);
    text_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    l->addSpacing(7);
    l->addWidget(text_);
    text_->setVisible(!text.isEmpty());
    body_ = new QVBoxLayout;
    body_->setContentsMargins(0, 12, 0, 0);
    body_->setSpacing(8);
    l->addLayout(body_);
    l->addSpacing(18);
    buttons_ = new QHBoxLayout;
    buttons_->setSpacing(8);
    buttons_->addStretch();
    l->addLayout(buttons_);
    setFocusPolicy(Qt::StrongFocus);
    parentWidget()->installEventFilter(this);
    hide();
}

Button *Sheet::add(const QString &text, Button::Kind k, std::function<void()> act, bool closes)
{
    auto *b = new Button(text, k);
    buttons_->addWidget(b);
    connect(b, &QAbstractButton::clicked, this, [this, act, closes] { if (closes) close(); if (act) act(); });
    return b;
}

void Sheet::setProgress(double p)
{
    if (!bar_) { bar_ = new QWidget; bar_->setFixedHeight(6); body_->addWidget(bar_); if (isVisible()) open(); }
    progress_ = p;
    update();
}

void Sheet::open()
{
    setGeometry(parentWidget()->rect());
    card_->setFixedWidth(400);
    card_->layout()->activate();
    int h = card_->layout()->hasHeightForWidth() ? card_->layout()->heightForWidth(400) : card_->sizeHint().height();
    card_->setFixedHeight(h);
    card_->move((width() - 400) / 2, std::max(20, (height() - h) * 2 / 5));
    show();
    raise();
    if (!isAncestorOf(QApplication::focusWidget())) setFocus();
    shown_.to(true);
}

void Sheet::close() { if (isHidden()) return; hide(); parentWidget()->removeEventFilter(this); deleteLater(); }
bool Sheet::eventFilter(QObject *, QEvent *e) { if (e->type() == QEvent::Resize && isVisible()) open(); return false; }

void Sheet::keyPressEvent(QKeyEvent *e)
{
    if (e->key() == Qt::Key_Escape && canEscape) { auto f = escaped; close(); if (f) f(); }
    else if (e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter) { if (auto *b = dynamic_cast<Button *>(buttons_->itemAt(buttons_->count() - 1)->widget()); b && b->isEnabled() && !b->danger()) b->click(); }     // nothing is lost by one key
}

void Sheet::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    const Colors &c = colors();
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(0, 0, 0, static_cast<int>((c.dark ? 120 : 60) * shown_.value())));
    p.drawRoundedRect(rect(), window()->isMaximized() ? 0 : 12, window()->isMaximized() ? 0 : 12);
    for (int i = 4; i; i--) box(p, QRectF(card_->geometry()).adjusted(-i, -i + 3, i, i + 3), 13 + i, QColor(0, 0, 0, c.dark ? 14 : 6), Qt::transparent);
    box(p, card_->geometry(), 13, c.dark ? QColor("#242427") : QColor("#ffffff"), c.dark ? QColor(255, 255, 255, 30) : QColor(0, 0, 0, 30));
    if (bar_) {
        QRectF r(bar_->mapTo(this, QPoint(0, 0)), bar_->size());
        box(p, r, 3, c.dark ? QColor("#3a3a3f") : QColor("#e2e2e5"), Qt::transparent);
        if (progress_ > 0) box(p, {r.x(), r.y(), std::max(6.0, r.width() * progress_), r.height()}, 3, c.on, Qt::transparent);
    }
}

// ── a window ────────────────────────────────────────────────────────────────

QWidget *dragBar() { return new DragBar; }

Window::Window()
{
    setWindowFlags(Qt::Window | Qt::FramelessWindowHint);
    setAttribute(Qt::WA_TranslucentBackground);
}

QWidget *Window::titleBar(const QList<QWidget *> &left)
{
    auto *bar = new DragBar;
    bar->setFixedHeight(44);
    auto *l = new QHBoxLayout(bar);
    l->setContentsMargins(left.isEmpty() ? 0 : 18, 0, 9, 0);
    l->setSpacing(8);
    for (auto *w : left) l->addWidget(w);
    l->addStretch();
    const char *names[] = {"Close", "Maximise", "Minimise"};
    for (int k : {2, 1, 0}) {
        auto *b = new WindowButton(k, names[k]);
        connect(b, &QAbstractButton::clicked, this, [this, k] { if (k == 0) close(); else if (k == 2) showMinimized(); else if (isMaximized()) showNormal(); else showMaximized(); });
        l->addWidget(b);
        if (k) l->addSpacing(-4);
    }
    return bar;
}

void Window::paintFrame(QPainter &p, int side)
{
    p.setRenderHint(QPainter::Antialiasing);
    const Colors &c = colors();
    bool square = isMaximized() || isFullScreen();
    QPainterPath all;
    all.addRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), square ? 0 : kRound, square ? 0 : kRound);
    p.fillPath(all, c.window);
    if (side) {
        p.save();
        p.setClipRect(0, 0, side, height());
        p.fillPath(all, c.side);
        p.restore();
        p.fillRect(side, 1, 1, height() - 2, c.line);
    }
    if (!square) { p.setPen(QPen(c.dark ? QColor("#3b3b40") : QColor("#c8c8cc"), 1)); p.setBrush(Qt::NoBrush); p.drawPath(all); }
}

void Window::showEvent(QShowEvent *e) { QWidget::showEvent(e); if (windowHandle()) windowHandle()->installEventFilter(this); }

// Without a frame of the desktop's, the window's own edges have to resize it.
bool Window::eventFilter(QObject *o, QEvent *e)
{
    if (o != windowHandle() || isMaximized() || isFullScreen()) return QWidget::eventFilter(o, e);
    if (e->type() != QEvent::MouseMove && e->type() != QEvent::MouseButtonPress) return false;
    auto *m = static_cast<QMouseEvent *>(e);
    QPointF p = m->position();
    Qt::Edges at;
    if (p.x() < kEdge) at |= Qt::LeftEdge; else if (p.x() >= width() - kEdge) at |= Qt::RightEdge;
    if (p.y() < kEdge) at |= Qt::TopEdge; else if (p.y() >= height() - kEdge) at |= Qt::BottomEdge;
    if (e->type() == QEvent::MouseMove) {
        if (m->buttons()) return false;
        if (!at) { unsetCursor(); return false; }
        bool x = at & (Qt::LeftEdge | Qt::RightEdge), y = at & (Qt::TopEdge | Qt::BottomEdge);
        setCursor(!y ? Qt::SizeHorCursor : !x ? Qt::SizeVerCursor : at == (Qt::LeftEdge | Qt::TopEdge) || at == (Qt::RightEdge | Qt::BottomEdge) ? Qt::SizeFDiagCursor : Qt::SizeBDiagCursor);
        return false;
    }
    if (!at || m->button() != Qt::LeftButton) return false;
    windowHandle()->startSystemResize(at);
    return true;
}

} // namespace kit
