#include "testmain.h"

#include "app/icons.h"
#include "app/theme.h"

#include <QApplication>
#include <QTest>

class LookTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void cleanupTestCase() { jp::applyUiTheme(1); }
    void graphiteInLightAndLightGrayInDark()
    {
        jp::applyUiTheme(1);
        QVERIFY(!jp::uiDark());
        QCOMPARE(jp::uiAccent(), QColor("#3A3D42"));
        const QString light = qApp->styleSheet().toLower();
        QVERIFY(light.contains("#3a3d42"));
        QVERIFY(!light.contains("#c9cdd4"));
        QVERIFY(light.contains("qpushbutton[primary=\"true\"] { background: #3a3d42; border: 1px solid #3a3d42; color: white;"));

        jp::applyUiTheme(2);
        QVERIFY(jp::uiDark());
        QCOMPARE(jp::uiAccent(), QColor("#C9CDD4"));
        const QString dark = qApp->styleSheet().toLower();
        QVERIFY(dark.contains("#c9cdd4"));
        QVERIFY(!dark.contains("#3a3d42"));
        QVERIFY(dark.contains("qpushbutton[primary=\"true\"] { background: #c9cdd4; border: 1px solid #c9cdd4; color: #101418;"));   // dark text on the light gray
    }
    void theLinesIconsAreThere()
    {
        for (const char *name : {"refresh-cw", "history", "trash-2", "calendar-clock", "download", "settings", "info", "power"})
            QVERIFY2(QFile::exists(QStringLiteral(":/icons/%1.svg").arg(QLatin1String(name))), name);
    }
};

JD_TEST(LookTests);
#include "look_test.moc"
