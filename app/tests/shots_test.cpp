#include "testmain.h"

#include "mainwindow.h"
#include "synccontroller.h"
#include "traymenu.h"
#include "trayicons.h"

#include "app/theme.h"
#include "app/icons.h"

#include <QDir>
#include <QMenu>
#include <QPainter>
#include <QTest>

using jd::SyncController;

// Pictures for people to look at: runs only when JD_SHOT_DIR names a folder. applyUiTheme changes the whole program's
// style, which is why this is kept out of an ordinary run.
class ShotTests : public QObject {
    Q_OBJECT
    QString m_dir;

private Q_SLOTS:
    void initTestCase()
    {
        m_dir = qEnvironmentVariable("JD_SHOT_DIR");
        if (m_dir.isEmpty()) QSKIP("JD_SHOT_DIR is not set");
        QVERIFY(QDir().mkpath(m_dir));
    }
    void cleanupTestCase()
    {
        if (!m_dir.isEmpty()) jp::applyUiTheme(1);
    }
    void mainWindows()
    {
        const QList<QPair<QString, QString>> states = {{"uptodate", "up-to-date"}, {"syncing", "syncing"}, {"needsyou", "needs-you"}, {"", "not-set-up"}};
        for (const int theme : {1, 2}) {
            jp::applyUiTheme(theme);
            for (const auto &s : states) {
                SyncController c;
                if (!s.first.isEmpty()) QVERIFY(c.applyDemoState(s.first));
                jd::MainWindow w(&c, true);
                w.resize(900, 620);
                w.show();
                QVERIFY(QTest::qWaitForWindowExposed(&w));
                QVERIFY(w.grab().save(QStringLiteral("%1/main-%2-%3.png").arg(m_dir, s.second, theme == 1 ? "light" : "dark")));
            }
        }
    }
    void trayMenus()
    {
        const QList<QPair<QString, QString>> states = {{"uptodate", "up-to-date"}, {"syncing", "syncing"}, {"paused", "paused"}, {"needsyou", "needs-you"}};
        for (const int theme : {1, 2}) {
            jp::applyUiTheme(theme);
            for (const auto &s : states) {
                SyncController c;
                QVERIFY(c.applyDemoState(s.first));
                jd::TrayMenu m(&c);
                QMenu *menu = m.menu();
                menu->ensurePolished();
                menu->resize(menu->sizeHint());
                QVERIFY(menu->grab().save(QStringLiteral("%1/tray-menu-%2-%3.png").arg(m_dir, s.second, theme == 1 ? "light" : "dark")));
            }
        }
    }
    void trayIcons()
    {
        const jd::TrayMark marks[] = {jd::TrayMark::Check, jd::TrayMark::Arrows, jd::TrayMark::Pause, jd::TrayMark::Exclamation};
        const int sizes[] = {16, 22, 32, 64};
        // one row per size, the four states side by side, on light and on dark
        for (const int zoom : {1, 5}) {
            const int cell = 76 * zoom;
            QImage im(2 * 4 * cell, (zoom == 1 ? 4 : 3) * cell, QImage::Format_ARGB32);
            QPainter p(&im);
            p.fillRect(QRect(0, 0, im.width() / 2, im.height()), QColor(0xF1, 0xF2, 0xF5));
            p.fillRect(QRect(im.width() / 2, 0, im.width() / 2, im.height()), QColor(0x17, 0x1A, 0x1F));
            for (int half = 0; half < 2; ++half)
                for (int col = 0; col < 4; ++col)
                    for (int row = 0; row < (zoom == 1 ? 4 : 3); ++row) {
                        const int px = sizes[row] * zoom;
                        const QPixmap pm = jd::trayPixmap(marks[col], px);
                        p.drawPixmap(half * im.width() / 2 + col * cell + (cell - px) / 2, row * cell + (cell - px) / 2, pm);
                    }
            p.end();
            QVERIFY(im.save(QStringLiteral("%1/tray-icons%2.png").arg(m_dir, zoom == 1 ? "" : "-zoom")));
        }
    }
};

JD_TEST(ShotTests);
#include "shots_test.moc"
