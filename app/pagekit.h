#pragma once
// The small pieces the main window's pages are drawn with (the Status page and the history screens): the window color, the card,
// and the plain-text labels. Text from the drive is never markup, so every label here is plain text.

#include <QFrame>
#include <QLabel>

class QColor;
class QTableView;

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
// A label that keeps its whole text (what a reader or a test asks for) and draws it cut short in the middle when the room is small.
// A file's name or a path is shown this way, never wrapped, never read as markup.
class ElidedLabel : public QLabel {
public:
    explicit ElidedLabel(QWidget *parent);
    void setFullText(const QString &t);
    QSize minimumSizeHint() const override;

protected:
    void paintEvent(QPaintEvent *) override;
};
QLabel *plainLabel(const QString &text, QWidget *parent, const char *name);
void setColor(QWidget *w, const QColor &c);
// The small capital heading above a card ("RECENT").
QLabel *sectionHeading(const QString &text, QWidget *parent, const char *name);
// The look of a list on a page: on a card, rounded, with a quiet header (the rows are 36 pixels high, set by the view).
void styleTable(QTableView *t);
QLabel *titleLabel(const QString &text, QWidget *parent, qreal pixels);

} // namespace jd
