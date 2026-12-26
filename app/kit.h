// kit.h -- the controls the library is made of. Ink on paper: black or white, hairlines, no accent colour.
#pragma once
#include <QAbstractButton>
#include <QAbstractSlider>
#include <QBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPainter>
#include <QVariantAnimation>
#include <functional>

namespace kit {

struct Colors {
    bool dark;
    QColor window, side, card, hover, press, line, text, dim, button, buttonHover, buttonText, buttonLine, on, onKnob, danger;
};
const Colors &colors();
void followDesktop(std::function<void()> changed);     // light or dark, now and when the desktop changes it
QPixmap glyph(const QString &name, int px, const QColor &c, qreal dpr);
QFont textFont(int px, int weight = QFont::Normal);

// 0 to 1 and back, for hovering and switching.
class Fade {
public:
    explicit Fade(QWidget *w, int ms = 120);
    void to(bool on);
    void jump(bool on);
    qreal value() const { return v_; }
private:
    QVariantAnimation a_;
    qreal v_ = 0;
};

class Button final : public QAbstractButton {
public:
    enum Kind { Primary, Quiet, Plain };               // Plain has no box until the pointer is on it
    Button(const QString &text, Kind k = Quiet, const QString &icon = {}, QWidget *parent = nullptr);
    void setIconName(const QString &i) { icon_ = i; updateGeometry(); update(); }
    void setDanger(bool d) { danger_ = d; update(); }
    bool danger() const { return danger_; }
    void setArrow(bool a) { arrow_ = a; updateGeometry(); }
    void setHeight(int h) { height_ = h; updateGeometry(); }
    QSize sizeHint() const override;
    QSize minimumSizeHint() const override { return sizeHint(); }
private:
    void paintEvent(QPaintEvent *) override;
    void enterEvent(QEnterEvent *) override { hover_.to(true); }
    void leaveEvent(QEvent *) override { hover_.to(false); }
    void keyPressEvent(QKeyEvent *e) override;
    Kind kind_;
    QString icon_;
    bool danger_ = false, arrow_ = false;
    int height_ = 30;
    Fade hover_;
};

class Toggle final : public QAbstractButton {
public:
    explicit Toggle(bool on, const QString &name, QWidget *parent = nullptr);
    QSize sizeHint() const override { return {40, 24}; }
private:
    void paintEvent(QPaintEvent *) override;
    Fade on_;
};

class Slider final : public QAbstractSlider {
public:
    Slider(int min, int max, int step, int value, const QString &name, QWidget *parent = nullptr);
    QSize sizeHint() const override { return {240, 24}; }
private:
    void paintEvent(QPaintEvent *) override;
    void mousePressEvent(QMouseEvent *e) override { drag(e); }
    void mouseMoveEvent(QMouseEvent *e) override { if (e->buttons()) drag(e); }
    void wheelEvent(QWheelEvent *e) override;          // the page scrolls, not the value
    void drag(QMouseEvent *e);
};

class Segments final : public QWidget {
public:
    Segments(const QStringList &items, int at, const QString &name, QWidget *parent = nullptr);
    int index() const { return at_; }
    void setIndex(int i) { at_ = i; update(); }
    std::function<void(int)> changed;
    QSize sizeHint() const override;
private:
    void paintEvent(QPaintEvent *) override;
    void mousePressEvent(QMouseEvent *e) override;
    void keyPressEvent(QKeyEvent *e) override;
    QRect part(int i) const;
    void pick(int i);
    QStringList items_;
    int at_;
};

struct MenuItem { QString text, icon, note; bool danger = false, checked = false; std::function<void()> act; };     // no text: a line
void showMenu(QWidget *anchor, const std::vector<MenuItem> &items, bool alignRight = false);

class Select final : public QAbstractButton {
public:
    Select(const QStringList &items, int at, const QString &name, QWidget *parent = nullptr);
    int index() const { return at_; }
    void setIndex(int i) { at_ = i; updateGeometry(); update(); }
    void setItems(const QStringList &items) { items_ = items; }
    std::function<void(int)> changed;
    QSize sizeHint() const override;
private:
    void paintEvent(QPaintEvent *) override;
    void enterEvent(QEnterEvent *) override { hover_.to(true); }
    void leaveEvent(QEvent *) override { hover_.to(false); }
    QStringList items_;
    int at_;
    Fade hover_;
};

QLabel *label(const QString &text, int px = 13, bool dim = false, int weight = QFont::Normal);
QLineEdit *field(const QString &text, const QString &name, int width = 240);

// A question or a message in the middle of the window. It deletes itself when it is closed.
class Sheet final : public QWidget {
public:
    Sheet(QWidget *window, const QString &title, const QString &text);
    QVBoxLayout *body() { return body_; }
    Button *add(const QString &text, Button::Kind k, std::function<void()> act = {}, bool closes = true);       // left to right
    void setText(const QString &t) { text_->setText(t); }
    void setProgress(double p);                        // shows a bar, 0 to 1
    void open();
    void close();
    bool canEscape = true;
    std::function<void()> escaped;
private:
    void paintEvent(QPaintEvent *) override;
    void keyPressEvent(QKeyEvent *e) override;
    bool eventFilter(QObject *o, QEvent *e) override;
    void mousePressEvent(QMouseEvent *) override {}
    QWidget *card_, *bar_ = nullptr;
    QVBoxLayout *body_;
    QHBoxLayout *buttons_;
    QLabel *text_;
    double progress_ = 0;
    Fade shown_;
};

QWidget *dragBar();                                    // moves the window it is in

// A window with a frame of our own: the desktops' differ too much.
class Window : public QWidget {
public:
    Window();
protected:
    QWidget *titleBar(const QList<QWidget *> &left = {});              // moves the window, and has its three buttons
    void paintFrame(QPainter &p, int side = 0);        // side: how wide the darker part on the left is
    void paintEvent(QPaintEvent *) override { QPainter p(this); paintFrame(p); }
    void showEvent(QShowEvent *e) override;
    bool eventFilter(QObject *o, QEvent *e) override;  // the edges resize it
};

} // namespace kit
