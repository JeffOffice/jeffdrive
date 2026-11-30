#include "mainwindow.h"

#include "statuspage.h"

#include "app/filescreen.h"

#include <QAbstractButton>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QHBoxLayout>
#include <QGuiApplication>
#include <QIcon>

namespace jd {

namespace {
struct PageDef {
    const char *key, *icon, *title;
};
const PageDef kPages[] = {
    {"status", "refresh-cw", QT_TRANSLATE_NOOP("jd::MainWindow", "Status")},
    {"history", "history", QT_TRANSLATE_NOOP("jd::MainWindow", "Version History")},
    {"deleted", "trash-2", QT_TRANSLATE_NOOP("jd::MainWindow", "Deleted Files")},
    {"restore", "calendar-clock", QT_TRANSLATE_NOOP("jd::MainWindow", "Restore to a Day")},
    {"export", "download", QT_TRANSLATE_NOOP("jd::MainWindow", "Export")},
};
const PageDef kComputerPages[] = {
    {"settings", "settings", QT_TRANSLATE_NOOP("jd::MainWindow", "Settings")},
    {"about", "info", QT_TRANSLATE_NOOP("jd::MainWindow", "About")},
};
}

MainWindow::MainWindow(SyncController *controller, bool hasTray, QWidget *parent)
    : QWidget(parent), m_controller(controller), m_hasTray(hasTray), m_screen(new jp::FileScreen(this))
{
    setWindowTitle(QStringLiteral("JeffDrive"));
    setWindowIcon(QIcon(QStringLiteral(":/app.png")));
    resize(900, 620);
    auto *h = new QHBoxLayout(this);
    h->setContentsMargins(0, 0, 0, 0);
    h->addWidget(m_screen);

    // (the File screen's "back" button leaves a document; this window has none)
    for (QAbstractButton *b : m_screen->findChildren<QAbstractButton *>())
        if (b->text().isEmpty() && !b->isCheckable()) b->hide();

    for (const PageDef &p : kPages)
        m_screen->addPage(QString::fromLatin1(p.key), QString::fromLatin1(p.icon), QCoreApplication::translate("jd::MainWindow", p.title));
    m_screen->addSection(QCoreApplication::translate("jd::MainWindow", "This computer"));
    for (const PageDef &p : kComputerPages)
        m_screen->addPage(QString::fromLatin1(p.key), QString::fromLatin1(p.icon), QCoreApplication::translate("jd::MainWindow", p.title));
    if (!hasTray)
        m_screen->addCommand(QStringLiteral("quit"), QStringLiteral("power"), QCoreApplication::translate("jd::MainWindow", "Quit JeffDrive"), [this] { Q_EMIT quitRequested(); });

    m_screen->setPageBuilder([this](const QString &key) -> QWidget * {
        if (key == QLatin1String("status")) {
            auto *page = new StatusPage(m_controller);
            connect(page, &StatusPage::openFolderRequested, this, &MainWindow::openFolderRequested);
            return page;
        }
        for (const PageDef &p : kPages)
            if (key == QLatin1String(p.key)) return titlePage(QCoreApplication::translate("jd::MainWindow", p.title));
        for (const PageDef &p : kComputerPages)
            if (key == QLatin1String(p.key)) return titlePage(QCoreApplication::translate("jd::MainWindow", p.title));
        return nullptr;
    });
    m_screen->showPage(QStringLiteral("status"));
}

void MainWindow::showPage(const QString &key) { m_screen->showPage(key); }

void MainWindow::bringForward()
{
    showNormal();
    raise();
    activateWindow();
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    if (m_quitting || qGuiApp->isSavingSession()) {   // quitting, or the computer is shutting down
        event->accept();
        return;
    }
    event->ignore();
    if (m_hasTray) hide();
    else showMinimized();
}

} // namespace jd
