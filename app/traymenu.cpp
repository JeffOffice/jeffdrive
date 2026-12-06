#include "traymenu.h"

#include "statusmodel.h"
#include "trayicons.h"

#include <QAction>
#include <QCoreApplication>
#include <QFileInfo>
#include <QFontMetrics>

namespace jd {

namespace {
constexpr int kRecentShown = 10;
}

TrayMenu::TrayMenu(SyncController *controller, QObject *parent) : QObject(parent), m_controller(controller), m_menu(new QMenu)
{
    connect(controller, &SyncController::changed, this, &TrayMenu::rebuild);
    rebuild();
}

void TrayMenu::rebuild()
{
    using State = SyncStatus::State;
    const SyncStatus &st = m_controller->status();
    const bool on = st.setUp;
    QMenu *m = m_menu.get();
    m->clear();

    // The status line: plain text that cannot be chosen, except a problem,
    // which opens the Status page.
    // (the Status page's own words: one place says what JeffDrive is doing)
    const StatusView view = StatusModel::view(st, m_controller->now(), m_controller->folder());
    const QString line = view.trayLine;
    // (the same picture for a disabled line, which Qt would gray out)
    QIcon mark;
    const QPixmap pm = markPixmap(view.mark, 16, 2);
    mark.addPixmap(pm, QIcon::Normal);
    mark.addPixmap(pm, QIcon::Disabled);
    QAction *status = m->addAction(mark, line);
    status->setObjectName(QStringLiteral("status"));
    if (on && (st.state == State::NeedsYou || st.state == State::CannotStart)) connect(status, &QAction::triggered, this, &TrayMenu::showStatusRequested);
    else status->setEnabled(false);
    if (!on) {   // no drive on this computer yet
        QAction *setup = m->addAction(QCoreApplication::translate("jd::TrayMenu", "Set Up JeffDrive\u2026"));
        setup->setObjectName(QStringLiteral("setUp"));
        connect(setup, &QAction::triggered, this, &TrayMenu::setUpRequested);
    }
    if (st.canRetry()) {
        QAction *retry = m->addAction(QCoreApplication::translate("jd::TrayMenu", "Try Again"));
        retry->setObjectName(QStringLiteral("retry"));
        connect(retry, &QAction::triggered, this, &TrayMenu::retryRequested);
    }
    m->addSeparator();

    QAction *folder = m->addAction(QCoreApplication::translate("jd::TrayMenu", "Open JeffDrive Folder"));
    folder->setEnabled(on && !m_controller->folder().isEmpty());
    connect(folder, &QAction::triggered, this, &TrayMenu::openFolderRequested);
    connect(m->addAction(QCoreApplication::translate("jd::TrayMenu", "Open JeffDrive")), &QAction::triggered, this, &TrayMenu::openWindowRequested);

    if (on) {
        QAction *share = m->addAction(QCoreApplication::translate("jd::TrayMenu", "Share a File\u2026"));
        share->setObjectName(QStringLiteral("shareFile"));
        connect(share, &QAction::triggered, this, &TrayMenu::shareFileRequested);
    }

    QMenu *recent = m->addMenu(QCoreApplication::translate("jd::TrayMenu", "Recently Changed"));
    recent->setEnabled(on);
    const QStringList files = m_controller->recentFiles();
    if (files.isEmpty()) {
        recent->addAction(QCoreApplication::translate("jd::TrayMenu", "Nothing yet"))->setEnabled(false);
    } else {
        const QFontMetrics fm(recent->font());
        for (int i = 0; i < files.size() && i < kRecentShown; ++i) {
            const QString path = files.at(i);
            QAction *a = recent->addAction(fm.elidedText(QFileInfo(path).fileName(), Qt::ElideMiddle, 320));
            a->setToolTip(path);
            connect(a, &QAction::triggered, this, [this, path] { Q_EMIT showInFolderRequested(path); });
        }
    }
    m->addSeparator();

    if (st.state == State::Paused) {
        QAction *resume = m->addAction(QCoreApplication::translate("jd::TrayMenu", "Resume Syncing"));
        connect(resume, &QAction::triggered, m_controller, &SyncController::resume);
    } else {
        QMenu *pause = m->addMenu(QCoreApplication::translate("jd::TrayMenu", "Pause Syncing"));
        pause->setEnabled(on && st.state != State::Starting && st.state != State::CannotStart);
        using Choice = SyncController::PauseChoice;
        const struct { const char *text; Choice choice; } choices[] = {
            {QT_TRANSLATE_NOOP("jd::TrayMenu", "For 1 Hour"), Choice::OneHour},
            {QT_TRANSLATE_NOOP("jd::TrayMenu", "Until Tomorrow"), Choice::UntilTomorrow},
            {QT_TRANSLATE_NOOP("jd::TrayMenu", "Until I Resume"), Choice::UntilResumed}};
        for (const auto &c : choices) {
            const Choice choice = c.choice;
            connect(pause->addAction(QCoreApplication::translate("jd::TrayMenu", c.text)), &QAction::triggered, m_controller, [this, choice] { m_controller->pause(choice); });
        }
    }
    connect(m->addAction(QCoreApplication::translate("jd::TrayMenu", "Settings")), &QAction::triggered, this, &TrayMenu::showSettingsRequested);
    m->addSeparator();
    connect(m->addAction(QCoreApplication::translate("jd::TrayMenu", "Quit JeffDrive")), &QAction::triggered, this, &TrayMenu::quitRequested);
}

} // namespace jd
