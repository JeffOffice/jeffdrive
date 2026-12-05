#include "testmain.h"

#include "aboutpage.h"
#include "mainwindow.h"

#include "app/theme.h"

#include <QDir>
#include <QScrollArea>
#include <QScrollBar>
#include <QTest>
#include <QTableView>
#include <QTabBar>

// Pictures of the About page for people to look at: runs only when JD_ABOUT_SHOT_DIR names a folder (applyUiTheme changes the whole
// program's style). Each is taken in the light and the dark theme, in the main window.
class AboutShotTests : public QObject {
    Q_OBJECT
    QString m_dir;

    bool grab(const QString &name, int theme, bool select, bool terms = false, bool qt = false)
    {
        jp::applyUiTheme(theme);
        QCoreApplication::setApplicationVersion(QStringLiteral(JD_VERSION));
        jd::SyncController c;
        jd::MainWindow w(&c, true);
        w.resize(960, 680);
        w.showPage(QStringLiteral("about"));
        w.show();
        if (!QTest::qWaitForWindowExposed(&w)) return false;
        if (select) {
            auto *tree = w.findChild<QTableView *>(QStringLiteral("aboutParts"));
            if (!tree) return false;
            tree->setFocus();
            QTest::keyClick(tree, Qt::Key_Home);
            QTest::keyClick(tree, Qt::Key_Down);
            auto *scroll = w.findChild<QScrollArea *>(QStringLiteral("aboutScroll"));
            if (scroll) scroll->verticalScrollBar()->setValue(scroll->verticalScrollBar()->maximum());
        }
        if (qt) {
            auto *page = w.findChild<jd::AboutPage *>();
            auto *scroll = w.findChild<QScrollArea *>(QStringLiteral("aboutScroll"));
            if (!page) return false;
            page->selectComponent(QStringLiteral("qt"));
            if (scroll) scroll->verticalScrollBar()->setValue(scroll->verticalScrollBar()->maximum());
        }
        if (terms) {
            auto *choice = w.findChild<QTabBar *>(QStringLiteral("aboutLicenseChoice"));
            auto *scroll = w.findChild<QScrollArea *>(QStringLiteral("aboutScroll"));
            if (!choice) return false;
            choice->setCurrentIndex(1);
            if (scroll) scroll->verticalScrollBar()->setValue(choice->mapTo(scroll->widget(), QPoint(0, 0)).y() - 40);
        }
        QCoreApplication::processEvents();
        return w.grab().save(QStringLiteral("%1/%2-%3.png").arg(m_dir, name, theme == 1 ? "light" : "dark"));
    }

private Q_SLOTS:
    void initTestCase()
    {
        m_dir = qEnvironmentVariable("JD_ABOUT_SHOT_DIR");
        if (m_dir.isEmpty()) QSKIP("JD_ABOUT_SHOT_DIR is not set");
        QVERIFY(QDir().mkpath(m_dir));
    }
    void cleanupTestCase()
    {
        if (!m_dir.isEmpty()) jp::applyUiTheme(1);
    }
    void pageTop()
    {
        for (const int theme : {1, 2}) QVERIFY(grab(QStringLiteral("about-top"), theme, false));
    }
    void withAComponentSelected()
    {
        for (const int theme : {1, 2}) QVERIFY(grab(QStringLiteral("about-selected"), theme, true));
    }
    void withTheQtRowSelected()
    {
        for (const int theme : {1, 2}) QVERIFY(grab(QStringLiteral("about-qt"), theme, false, false, true));
    }
    void withTheAdditionalTermsChosen()
    {
        for (const int theme : {1, 2}) QVERIFY(grab(QStringLiteral("about-terms"), theme, false, true));
    }
};

JD_TEST(AboutShotTests);

#include "aboutshots_test.moc"
