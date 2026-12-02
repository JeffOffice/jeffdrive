#include "trayicons.h"

#include <QIconEngine>
#include <QPainter>
#include <QPainterPath>
#include <QPolygonF>
#include <algorithm>
#include <cmath>

namespace jd {

namespace {

const QColor kGraphite(0x3A, 0x3D, 0x42);

// The mark's glyph, in white, inside the disc at `c` with radius `r`.
void drawGlyph(QPainter &p, TrayMark mark, const QPointF &c, qreal r)
{
    QPen pen(Qt::white, r * 0.30, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
    p.setPen(pen);
    p.setBrush(Qt::NoBrush);
    switch (mark) {
    case TrayMark::Check: {
        QPainterPath path;
        path.moveTo(c + QPointF(-0.46, 0.02) * r);
        path.lineTo(c + QPointF(-0.10, 0.38) * r);
        path.lineTo(c + QPointF(0.50, -0.34) * r);
        p.drawPath(path);
        break;
    }
    case TrayMark::Arrows: {
        // two arcs chasing each other, each with a head
        const QRectF box(c.x() - 0.52 * r, c.y() - 0.52 * r, 1.04 * r, 1.04 * r);
        p.setPen(QPen(Qt::white, r * 0.26, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.drawArc(box, 20 * 16, 130 * 16);
        p.drawArc(box, 200 * 16, 130 * 16);
        p.setPen(Qt::NoPen);
        p.setBrush(Qt::white);
        for (const qreal deg : {150.0, 330.0}) {   // heads where the arcs end
            const qreal a = qDegreesToRadians(deg);
            const QPointF tip(c.x() + 0.52 * r * std::cos(a), c.y() - 0.52 * r * std::sin(a));
            const QPointF dir(-std::sin(a), -std::cos(a));   // the way the arc runs
            const QPointF out(std::cos(a), -std::sin(a));
            QPolygonF head;
            head << tip + dir * 0.34 * r << tip + out * 0.34 * r - dir * 0.10 * r << tip - out * 0.34 * r - dir * 0.10 * r;
            p.drawPolygon(head);
        }
        break;
    }
    case TrayMark::Pause:
        p.setPen(Qt::NoPen);
        p.setBrush(Qt::white);
        p.drawRoundedRect(QRectF(c.x() - 0.42 * r, c.y() - 0.48 * r, 0.30 * r, 0.96 * r), 0.1 * r, 0.1 * r);
        p.drawRoundedRect(QRectF(c.x() + 0.12 * r, c.y() - 0.48 * r, 0.30 * r, 0.96 * r), 0.1 * r, 0.1 * r);
        break;
    case TrayMark::Exclamation:
        p.drawLine(QPointF(c.x(), c.y() - 0.50 * r), QPointF(c.x(), c.y() + 0.12 * r));
        p.setPen(Qt::NoPen);
        p.setBrush(Qt::white);
        p.drawEllipse(QPointF(c.x(), c.y() + 0.50 * r), 0.19 * r, 0.19 * r);
        break;
    case TrayMark::None:
        break;
    }
}

void drawDisc(QPainter &p, TrayMark mark, const QPointF &c, qreal r)
{
    p.setPen(Qt::NoPen);
    p.setBrush(markColor(mark));
    p.drawEllipse(c, r, r);
    drawGlyph(p, mark, c, r);
}

QPixmap blank(int pixels, qreal dpr)
{
    QPixmap pm(pixels, pixels);
    pm.setDevicePixelRatio(dpr);
    pm.fill(Qt::transparent);
    return pm;
}

class TrayEngine : public QIconEngine {
public:
    explicit TrayEngine(TrayMark mark) : m_mark(mark) {}
    QIconEngine *clone() const override { return new TrayEngine(m_mark); }
    void paint(QPainter *painter, const QRect &rect, QIcon::Mode, QIcon::State) override
    {
        const int side = std::min(rect.width(), rect.height());
        painter->drawPixmap(rect.topLeft(), trayPixmap(m_mark, side));
    }
    QPixmap pixmap(const QSize &size, QIcon::Mode, QIcon::State) override
    {
        return trayPixmap(m_mark, std::max(1, std::min(size.width(), size.height())));
    }
    QSize actualSize(const QSize &size, QIcon::Mode, QIcon::State) override
    {
        const int side = std::min(size.width(), size.height());
        return QSize(side, side);
    }

private:
    TrayMark m_mark;
};

} // namespace

QColor markColor(TrayMark mark)
{
    switch (mark) {
    case TrayMark::Check: return QColor(0x13, 0x77, 0x3A);
    case TrayMark::Arrows: return QColor(0x1A, 0x5F, 0xD6);
    case TrayMark::Pause: return QColor(0x6B, 0x72, 0x80);
    case TrayMark::Exclamation: return QColor(0xD9, 0x2D, 0x20);
    case TrayMark::None: break;
    }
    return QColor(0x6B, 0x72, 0x80);
}

TrayMark markFor(const SyncStatus &s)
{
    if (!s.setUp) return TrayMark::None;
    switch (s.state) {
    case SyncStatus::State::UpToDate: return TrayMark::Check;
    case SyncStatus::State::Syncing:
    case SyncStatus::State::Starting: return TrayMark::Arrows;
    case SyncStatus::State::Paused:
    case SyncStatus::State::NotConnected: return TrayMark::Pause;
    case SyncStatus::State::NeedsYou:
    case SyncStatus::State::CannotStart: return TrayMark::Exclamation;
    }
    return TrayMark::None;
}

QPixmap trayPixmap(TrayMark mark, int size)
{
    QPixmap pm = blank(size, 1);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing);
    const qreal s = size;
    // the tile, with a faint light edge so it shows on a dark panel too
    p.setPen(QPen(QColor(255, 255, 255, 70), std::max(1.0, s / 32)));
    p.setBrush(kGraphite);
    const qreal inset = std::max(1.0, s / 32) / 2;
    p.drawRoundedRect(QRectF(inset, inset, s - 2 * inset, s - 2 * inset), s * 0.22, s * 0.22);
    // the J: a stem with a hook to the left
    QPainterPath j;
    j.moveTo(s * 0.47, s * 0.17);
    j.lineTo(s * 0.47, s * 0.55);
    j.cubicTo(QPointF(s * 0.47, s * 0.76), QPointF(s * 0.19, s * 0.78), QPointF(s * 0.19, s * 0.54));
    p.setPen(QPen(Qt::white, s * 0.17, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.setBrush(Qt::NoBrush);
    p.drawPath(j);
    if (mark != TrayMark::None) {
        // the mark at the lower right, set off from the tile by a gap
        const qreal r = s * 0.27;
        const QPointF c(s - r - s * 0.03, s - r - s * 0.03);
        p.setCompositionMode(QPainter::CompositionMode_Clear);
        p.setPen(Qt::NoPen);
        p.setBrush(Qt::black);
        p.drawEllipse(c, r + s * 0.05, r + s * 0.05);
        p.setCompositionMode(QPainter::CompositionMode_SourceOver);
        drawDisc(p, mark, c, r);
    }
    return pm;
}

QIcon trayIcon(TrayMark mark) { return QIcon(new TrayEngine(mark)); }

QPixmap markPixmap(TrayMark mark, int size, qreal dpr)
{
    QPixmap pm = blank(qRound(size * dpr), dpr);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing);
    const qreal r = size / 2.0;
    if (mark == TrayMark::None) {
        p.setPen(QPen(markColor(mark), std::max(1.5, size / 12.0)));
        p.setBrush(Qt::NoBrush);
        p.drawEllipse(QPointF(r, r), r - 1, r - 1);
    } else {
        drawDisc(p, mark, QPointF(r, r), r);
    }
    return pm;
}

} // namespace jd
