#include "pagekit.h"

#include "app/icons.h"
#include "app/plaintext.h"

#include <QEvent>
#include <QLabel>
#include <QPainter>
#include <QPaintEvent>
#include <QTableView>

namespace jd {

void onWindowColor(QWidget *w)
{
    QPalette pal = w->palette();
    pal.setColor(QPalette::Window, jp::uiWindow());
    w->setPalette(pal);
    w->setAutoFillBackground(true);
}

Card::Card(QWidget *parent) : QFrame(parent) { setFrameShape(QFrame::NoFrame); }

void Card::setDanger(bool on)
{
    m_danger = on;
    update();
}

void Card::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.setBrush(jp::uiCard());
    p.setPen(m_danger ? jp::uiDanger() : jp::uiLine());
    p.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 8, 8);
}

void Card::changeEvent(QEvent *e)
{
    QFrame::changeEvent(e);
    if (e->type() == QEvent::ApplicationPaletteChange || e->type() == QEvent::StyleChange) update();
}

ElidedLabel::ElidedLabel(QWidget *parent) : QLabel(parent)
{
    setTextFormat(Qt::PlainText);
    setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
}
void ElidedLabel::setFullText(const QString &t)
{
    setText(t);
    setToolTip(jp::plainToolTip(t));
    updateGeometry();
}
QSize ElidedLabel::minimumSizeHint() const { return QSize(40, QLabel::sizeHint().height()); }
void ElidedLabel::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setPen(palette().color(QPalette::WindowText));
    const QRect r = contentsRect();
    p.drawText(r, int(alignment()) | Qt::AlignVCenter, fontMetrics().elidedText(text(), Qt::ElideMiddle, r.width()));
}

QLabel *plainLabel(const QString &text, QWidget *parent, const char *name)
{
    auto *l = new QLabel(text, parent);
    l->setObjectName(QLatin1String(name));
    l->setTextFormat(Qt::PlainText);
    l->setWordWrap(true);
    return l;
}
void setColor(QWidget *w, const QColor &c)
{
    QPalette pal = w->palette();
    pal.setColor(QPalette::WindowText, c);
    pal.setColor(QPalette::Text, c);
    w->setPalette(pal);
}
// The small capital heading above a card ("RECENT").
QLabel *sectionHeading(const QString &text, QWidget *parent, const char *name)
{
    QLabel *l = plainLabel(text, parent, name);
    QFont f = l->font();
    f.setPixelSize(11);
    f.setWeight(QFont::Medium);
    f.setCapitalization(QFont::AllUppercase);
    f.setLetterSpacing(QFont::PercentageSpacing, 106);
    l->setFont(f);
    return l;
}
QLabel *titleLabel(const QString &text, QWidget *parent, qreal pixels)
{
    auto *l = new QLabel(text, parent);
    l->setTextFormat(Qt::PlainText);
    QFont f = l->font();
    f.setPixelSize(int(pixels));
    f.setWeight(QFont::DemiBold);
    l->setFont(f);
    return l;
}

void styleTable(QTableView *t)
{
    t->setStyleSheet(QStringLiteral("QTableView { background: %1; border: 1px solid %2; border-radius: 8px; outline: 0; }"
                                    "QTableView::item { padding: 0 10px; border: none; }"
                                    "QHeaderView { background: transparent; border: none; }"
                                    "QHeaderView::section { background: transparent; color: %3; border: none; border-bottom: 1px solid %2; padding: 6px 10px; font-size: 11px; }")
                         .arg(jp::uiCard().name(), jp::uiLine().name(), jp::uiMuted().name()));
}

} // namespace jd
