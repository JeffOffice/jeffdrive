#pragma once
// The small pieces the main window's pages are drawn with (the Status page and the history screens): the window color, the card,
// and the plain-text labels. Text from the drive is never markup, so every label here is plain text.

#include <QFrame>

class QLabel;
class QColor;

namespace jd {

// The page sits on the window color, not the scroll area's gray.
void onWindowColor(QWidget *w);
// A frame with the card's color and line; red when it holds a problem.
class Card : public QFrame {
public:
    explicit Card(QWidget *parent);
    void setDanger(bool on);

protected:
    void paintEvent(QPaintEvent *) override;
    void changeEvent(QEvent *e) override;

private:
    bool m_danger = false;
};
QLabel *plainLabel(const QString &text, QWidget *parent, const char *name);
void setColor(QWidget *w, const QColor &c);
// The small capital heading above a card ("RECENT").
QLabel *sectionHeading(const QString &text, QWidget *parent, const char *name);
QLabel *titleLabel(const QString &text, QWidget *parent, qreal pixels);

} // namespace jd
