#include "statuspage.h"

#include "trayicons.h"

#include "app/icons.h"

#include <QAction>
#include <QCoreApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QMenu>
#include <QPushButton>
#include <QVBoxLayout>

namespace jd {

namespace {
// the page sits on the window color, not the scroll area's gray
void onWindowColor(QWidget *w)
{
    QPalette pal = w->palette();
    pal.setColor(QPalette::Window, jp::uiWindow());
    w->setPalette(pal);
    w->setAutoFillBackground(true);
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
}

StatusPage::StatusPage(SyncController *controller, QWidget *parent) : QWidget(parent), m_controller(controller)
{
    onWindowColor(this);
    auto *v = new QVBoxLayout(this);
    v->setContentsMargins(32, 28, 32, 28);
    v->setSpacing(8);

    auto *row = new QHBoxLayout;
    row->setSpacing(10);
    m_mark = new QLabel(this);
    m_mark->setFixedSize(24, 24);
    m_line = titleLabel(QString(), this, 20);
    m_line->setObjectName(QStringLiteral("statusLine"));
    row->addWidget(m_mark);
    row->addWidget(m_line, 1);
    v->addLayout(row);

    m_detail = new QLabel(this);
    m_detail->setObjectName(QStringLiteral("statusDetail"));
    m_detail->setTextFormat(Qt::PlainText);
    v->addWidget(m_detail);
    v->addSpacing(12);

    auto *buttons = new QHBoxLayout;
    buttons->setSpacing(8);
    m_setup = new QPushButton(QCoreApplication::translate("jd::StatusPage", "Set Up JeffDrive"), this);
    m_setup->setObjectName(QStringLiteral("setUp"));
    connect(m_setup, &QPushButton::clicked, this, &StatusPage::setUpRequested);
    m_folder = new QPushButton(QCoreApplication::translate("jd::StatusPage", "Open Folder"), this);
    m_folder->setObjectName(QStringLiteral("openFolder"));
    connect(m_folder, &QPushButton::clicked, this, &StatusPage::openFolderRequested);
    m_pause = new QPushButton(this);
    m_pause->setObjectName(QStringLiteral("pause"));
    m_retry = new QPushButton(QCoreApplication::translate("jd::StatusPage", "Try Again"), this);
    m_retry->setObjectName(QStringLiteral("retry"));
    connect(m_retry, &QPushButton::clicked, this, &StatusPage::retryRequested);
    m_reenter = new QPushButton(QCoreApplication::translate("jd::StatusPage", "Enter the Keys Again\u2026"), this);
    m_reenter->setObjectName(QStringLiteral("reenterKeys"));
    connect(m_reenter, &QPushButton::clicked, this, &StatusPage::reenterKeysRequested);
    buttons->addWidget(m_setup);
    buttons->addWidget(m_folder);
    buttons->addWidget(m_pause);
    buttons->addWidget(m_retry);
    buttons->addWidget(m_reenter);
    buttons->addStretch(1);
    v->addLayout(buttons);
    v->addStretch(1);

    connect(controller, &SyncController::changed, this, &StatusPage::refresh);
    refresh();
}

void StatusPage::refresh()
{
    const SyncStatus &st = m_controller->status();
    m_mark->setPixmap(markPixmap(markFor(st), 24, devicePixelRatioF()));
    m_line->setText(st.headline());
    const QString detail = st.detail(m_controller->now());
    m_detail->setText(detail);
    m_detail->setVisible(!detail.isEmpty());
    m_setup->setVisible(!st.setUp);
    m_folder->setVisible(st.setUp);
    const bool running = st.state != SyncStatus::State::Starting && st.state != SyncStatus::State::CannotStart;
    m_pause->setVisible(st.setUp && running);
    m_retry->setVisible(st.canRetry());
    m_reenter->setVisible(st.setUp && st.keysMissing);
    m_folder->setEnabled(!m_controller->folder().isEmpty());

    if (m_pause->menu()) {
        m_pause->menu()->deleteLater();
        m_pause->setMenu(nullptr);
    }
    if (st.state == SyncStatus::State::Paused) {
        m_pause->setText(QCoreApplication::translate("jd::StatusPage", "Resume Syncing"));
        disconnect(m_pause, &QPushButton::clicked, nullptr, nullptr);
        connect(m_pause, &QPushButton::clicked, m_controller, &SyncController::resume);
    } else {
        // the same three choices as the tray menu
        m_pause->setText(QCoreApplication::translate("jd::StatusPage", "Pause Syncing"));
        disconnect(m_pause, &QPushButton::clicked, nullptr, nullptr);
        auto *menu = new QMenu(m_pause);
        using Choice = SyncController::PauseChoice;
        SyncController *c = m_controller;
        connect(menu->addAction(QCoreApplication::translate("jd::StatusPage", "For 1 Hour")), &QAction::triggered, c, [c] { c->pause(Choice::OneHour); });
        connect(menu->addAction(QCoreApplication::translate("jd::StatusPage", "Until Tomorrow")), &QAction::triggered, c, [c] { c->pause(Choice::UntilTomorrow); });
        connect(menu->addAction(QCoreApplication::translate("jd::StatusPage", "Until I Resume")), &QAction::triggered, c, [c] { c->pause(Choice::UntilResumed); });
        m_pause->setMenu(menu);
    }
}

QWidget *titlePage(const QString &title, QWidget *parent)
{
    auto *page = new QWidget(parent);
    onWindowColor(page);
    auto *v = new QVBoxLayout(page);
    v->setContentsMargins(32, 28, 32, 28);
    v->addWidget(titleLabel(title, page, 20));
    v->addStretch(1);
    return page;
}

} // namespace jd
