#include "testmain.h"

#include "trayicons.h"

#include <QTest>

using jd::TrayMark;

namespace {
const TrayMark kMarks[] = {TrayMark::Check, TrayMark::Arrows, TrayMark::Pause, TrayMark::Exclamation};

int opaquePixels(const QImage &im)
{
    int n = 0;
    for (int y = 0; y < im.height(); ++y)
        for (int x = 0; x < im.width(); ++x)
            if (qAlpha(im.pixel(x, y)) > 128) ++n;
    return n;
}

// Which pixels of the mark's own corner are white (the glyph), whatever the disc's color is.
QImage glyphMask(TrayMark mark, int size)
{
    const QImage im = jd::trayPixmap(mark, size).toImage().convertToFormat(QImage::Format_ARGB32);
    QImage mask(size, size, QImage::Format_Mono);
    mask.fill(0);
    for (int y = size / 2; y < size; ++y)
        for (int x = size / 2; x < size; ++x) {
            const QRgb p = im.pixel(x, y);
            if (qAlpha(p) > 200 && qRed(p) > 200 && qGreen(p) > 200 && qBlue(p) > 200) mask.setPixel(x, y, 1);
        }
    return mask;
}
}

class TrayIconTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void everyStateDrawsSomethingAtEverySize()
    {
        for (const TrayMark m : kMarks)
            for (const int size : {16, 22, 24, 32, 64}) {
                const QPixmap pm = jd::trayPixmap(m, size);
                QCOMPARE(pm.size(), QSize(size, size));
                QVERIFY2(opaquePixels(pm.toImage()) > size * size / 3, qPrintable(QString("mark %1 size %2").arg(int(m)).arg(size)));
            }
    }
    void theFourStatesDiffer()
    {
        for (const int size : {16, 22, 32})
            for (int i = 0; i < 4; ++i)
                for (int j = i + 1; j < 4; ++j)
                    QVERIFY2(jd::trayPixmap(kMarks[i], size).toImage() != jd::trayPixmap(kMarks[j], size).toImage(), qPrintable(QString("%1 vs %2 at %3").arg(i).arg(j).arg(size)));
    }
    void theShapesDifferNotOnlyTheColors()
    {
        // the white glyphs alone, with the colors taken away
        for (const int size : {16, 22, 32})
            for (int i = 0; i < 4; ++i)
                for (int j = i + 1; j < 4; ++j) {
                    const QImage a = glyphMask(kMarks[i], size), b = glyphMask(kMarks[j], size);
                    QVERIFY2(a != b, qPrintable(QString("glyphs %1 vs %2 at %3").arg(i).arg(j).arg(size)));
                    QVERIFY2(a.sizeInBytes() > 0, "mask exists");
                }
    }
    void theIconAnswersEachSizeTheSystemAsks()
    {
        for (const TrayMark m : kMarks) {
            const QIcon icon = jd::trayIcon(m);
            QVERIFY(!icon.isNull());
            for (const int size : {16, 22, 24, 32}) {
                const QPixmap pm = icon.pixmap(size);
                QVERIFY(!pm.isNull());
                QCOMPARE(pm.size(), QSize(size, size));
                QVERIFY(opaquePixels(pm.toImage()) > 0);
            }
            // twice as sharp: 16 logical pixels on a screen that has 2 to each
            const QPixmap hi = icon.pixmap(QSize(16, 16), 2.0);
            QCOMPARE(hi.size(), QSize(32, 32));
            QCOMPARE(hi.devicePixelRatio(), 2.0);
            QImage same = hi.toImage();
            same.setDevicePixelRatio(1);
            QCOMPARE(same, jd::trayPixmap(m, 32).toImage());
        }
    }
    void statusPicksTheMark()
    {
        jd::SyncStatus s;
        QCOMPARE(jd::markFor(s), TrayMark::None);   // not set up
        s.setUp = true;
        using S = jd::SyncStatus::State;
        const QList<QPair<S, TrayMark>> expect = {{S::UpToDate, TrayMark::Check}, {S::Syncing, TrayMark::Arrows}, {S::Paused, TrayMark::Pause},
                                                  {S::NotConnected, TrayMark::Pause}, {S::NeedsYou, TrayMark::Exclamation}};
        for (const auto &e : expect) {
            s.state = e.first;
            QCOMPARE(jd::markFor(s), e.second);
        }
    }
    void markPixmapsAreSharpOnAHighDensityScreen()
    {
        const QPixmap pm = jd::markPixmap(TrayMark::Check, 24, 2.0);
        QCOMPARE(pm.size(), QSize(48, 48));
        QCOMPARE(pm.devicePixelRatio(), 2.0);
        QVERIFY(opaquePixels(pm.toImage()) > 0);
        QVERIFY(jd::markPixmap(TrayMark::None, 24).toImage() != jd::markPixmap(TrayMark::Check, 24).toImage());
    }
};

JD_TEST(TrayIconTests);
#include "trayicons_test.moc"
