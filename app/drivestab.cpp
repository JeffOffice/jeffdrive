#include "drivestab.h"

#include "pagekit.h"
#include "storagepresets.h"

#include "app/icons.h"

#include <QComboBox>
#include <QCoreApplication>
#include <QDir>
#include <QEvent>
#include <QFileInfo>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLocale>
#include <QMessageBox>
#include <QPushButton>
#include <QVBoxLayout>

namespace jd {

namespace {

constexpr int kLabelWidth = 150;

QString say(const char *text) { return QCoreApplication::translate("jd::DrivesTab", text); }

} // namespace

DrivesTab::DrivesTab(const DriveConfig &drive, QWidget *parent) : QWidget(parent)
{
    auto *v = new QVBoxLayout(this);
    v->setContentsMargins(0, 8, 0, 8);
    v->setSpacing(10);

    m_heading = sectionHeading(QString(), this, "driveHeading");
    v->addWidget(m_heading);
    auto *card = new Card(this);
    auto *g = new QGridLayout(card);
    g->setContentsMargins(14, 12, 14, 12);
    g->setHorizontalSpacing(12);
    g->setVerticalSpacing(8);
    g->setColumnMinimumWidth(0, kLabelWidth);
    g->setColumnStretch(1, 1);

    auto row = [&](int r, const char *labelText, const char *labelName, QWidget *value) {
        QLabel *l = plainLabel(say(labelText), card, labelName);
        g->addWidget(l, r, 0, Qt::AlignVCenter);
        g->addWidget(value, r, 1);
        return l;
    };
    m_folder = new ElidedLabel(card);
    m_folder->setObjectName(QStringLiteral("driveFolder"));
    m_folder->setAccessibleName(say("Drive folder"));
    m_open = new QPushButton(say("Open Folder"), card);
    m_open->setObjectName(QStringLiteral("openFolderButton"));
    m_open->setAccessibleName(say("Open Folder"));
    auto *folderRow = new QHBoxLayout;
    folderRow->setSpacing(8);
    folderRow->addWidget(m_folder, 1);
    folderRow->addWidget(m_open, 0);
    auto *folderWidget = new QWidget(card);
    folderWidget->setLayout(folderRow);
    folderRow->setContentsMargins(0, 0, 0, 0);
    row(0, "Folder", "driveFolderLabel", folderWidget);
    m_service = plainLabel(QString(), card, "driveService");
    row(1, "Storage service", "driveServiceLabel", m_service);
    m_bucket = plainLabel(QString(), card, "driveBucket");
    row(2, "Bucket", "driveBucketLabel", m_bucket);
    m_prefix = plainLabel(QString(), card, "drivePrefix");
    m_prefixLabel = row(3, "Place in the bucket", "drivePrefixLabel", m_prefix);
    m_computer = plainLabel(QString(), card, "driveComputer");
    row(4, "This computer's name", "driveComputerLabel", m_computer);
    m_encryption = plainLabel(QString(), card, "driveEncryption");
    row(5, "Encryption", "driveEncryptionLabel", m_encryption);
    m_connection = plainLabel(QString(), card, "driveConnection");
    row(6, "Connection", "driveConnectionLabel", m_connection);
    setConnection(std::nullopt);
    v->addWidget(card);

    // How long old versions and deleted files are kept: a setting of the whole drive.
    auto *keep = new Card(this);
    auto *kg = new QGridLayout(keep);
    kg->setContentsMargins(14, 12, 14, 12);
    kg->setHorizontalSpacing(12);
    kg->setVerticalSpacing(8);
    kg->setColumnStretch(0, 1);
    m_retentionLabel = plainLabel(say("Keep old versions and deleted files for"), keep, "retentionLabel");
    m_retentionLabel->setWordWrap(true);
    m_retention = new QComboBox(keep);
    m_retention->setObjectName(QStringLiteral("retentionCombo"));
    m_retention->setAccessibleName(say("Keep old versions and deleted files for"));
    for (uint64_t days : {uint64_t(7), uint64_t(30), uint64_t(365), kForeverDays}) m_retention->addItem(retentionText(days), QVariant::fromValue(quint64(days)));
    m_retention->setCurrentIndex(-1);
    m_retention->setEnabled(false);
    kg->addWidget(m_retentionLabel, 0, 0, Qt::AlignVCenter);
    kg->addWidget(m_retention, 0, 1);
    auto *noteRow = new QHBoxLayout;
    noteRow->setSpacing(8);
    m_retentionNote = plainLabel(QString(), keep, "retentionNote");
    m_retentionNote->setWordWrap(true);
    m_retentionNote->hide();
    m_retentionUndo = new QPushButton(say("Undo"), keep);
    m_retentionUndo->setObjectName(QStringLiteral("retentionUndo"));
    m_retentionUndo->setAccessibleName(say("Undo"));
    m_retentionUndo->hide();
    noteRow->addWidget(m_retentionNote, 1);
    noteRow->addWidget(m_retentionUndo, 0);
    kg->addLayout(noteRow, 1, 0, 1, 2);
    m_retentionProblem = plainLabel(QString(), keep, "retentionProblem");
    m_retentionProblem->setWordWrap(true);
    m_retentionProblem->hide();
    kg->addWidget(m_retentionProblem, 2, 0, 1, 2);
    // What cleanup would do (nothing is removed yet): asked for, because it reads the whole drive.
    m_cleanupCheck = new QPushButton(say("Check What Could Be Freed"), keep);
    m_cleanupCheck->setObjectName(QStringLiteral("cleanupCheck"));
    m_cleanupCheck->setAccessibleName(say("Check What Could Be Freed"));
    kg->addWidget(m_cleanupCheck, 3, 0, 1, 2, Qt::AlignLeft);
    m_cleanupNote = plainLabel(QString(), keep, "cleanupNote");
    m_cleanupNote->setWordWrap(true);
    m_cleanupNote->hide();
    kg->addWidget(m_cleanupNote, 4, 0, 1, 2);
    auto *pausedRow = new QHBoxLayout;
    pausedRow->setSpacing(8);
    m_cleanupPaused = plainLabel(QString(), keep, "cleanupPaused");
    m_cleanupPaused->setWordWrap(true);
    m_cleanupPaused->hide();
    m_cleanupRetire = new QPushButton(say("This computer is gone for good"), keep);
    m_cleanupRetire->setObjectName(QStringLiteral("cleanupRetire"));
    m_cleanupRetire->setAccessibleName(say("This computer is gone for good"));
    m_cleanupRetire->hide();
    pausedRow->addWidget(m_cleanupPaused, 1);
    pausedRow->addWidget(m_cleanupRetire, 0);
    kg->addLayout(pausedRow, 5, 0, 1, 2);
    v->addWidget(keep);

    // The one button that cannot be taken back: alone, on the left, in red.
    m_problem = plainLabel(QString(), this, "disconnectProblem");
    m_problem->hide();
    v->addSpacing(14);
    v->addWidget(m_problem);
    auto *bottom = new QHBoxLayout;
    m_disconnect = new QPushButton(say("Disconnect This Computer"), this);
    m_disconnect->setObjectName(QStringLiteral("disconnectButton"));
    m_disconnect->setAccessibleName(say("Disconnect This Computer"));
    m_waiting = plainLabel(QString(), this, "disconnectWaiting");
    m_waiting->hide();
    bottom->addWidget(m_disconnect, 0);
    bottom->addWidget(m_waiting, 0);
    bottom->addStretch(1);
    bottom->setSpacing(12);
    v->addLayout(bottom);
    v->addStretch(1);

    connect(m_open, &QPushButton::clicked, this, &DrivesTab::openFolderRequested);
    connect(m_disconnect, &QPushButton::clicked, this, &DrivesTab::askToDisconnect);
    connect(m_retention, &QComboBox::currentIndexChanged, this, &DrivesTab::retentionPicked);
    connect(m_retentionUndo, &QPushButton::clicked, this, [this] {
        if (m_retentionBusy) return;
        m_retentionBusy = true;
        showRetentionRow();
        Q_EMIT retentionUndoRequested(m_view.newestDevice, m_view.newestNumber);
    });
    connect(m_cleanupCheck, &QPushButton::clicked, this, [this] {
        if (m_cleanupBusy) return;
        m_cleanupBusy = true;
        m_cleanupCheck->setEnabled(false);
        m_cleanupNote->setText(say("Checking your drive…"));
        m_cleanupNote->show();
        Q_EMIT cleanupCheckRequested();
    });
    connect(m_cleanupRetire, &QPushButton::clicked, this, &DrivesTab::askToRetire);
    setDrive(drive);
    recolor();
}

QString DrivesTab::driveName(const DriveConfig &drive)
{
    QString name = QFileInfo(QDir::fromNativeSeparators(drive.folder)).fileName();
    if (name.isEmpty()) name = drive.folder;
    return name;
}

void DrivesTab::setDrive(const DriveConfig &drive)
{
    m_name = driveName(drive);
    m_heading->setText(m_name);
    m_folder->setFullText(QDir::toNativeSeparators(drive.folder));
    m_service->setText(serviceNameForEndpoint(drive.endpoint));
    m_bucket->setText(drive.bucket);
    QString prefix = drive.prefix;
    while (prefix.endsWith(QLatin1Char('/'))) prefix.chop(1);
    m_prefix->setText(prefix);
    m_prefix->setVisible(!prefix.isEmpty());
    m_prefixLabel->setVisible(!prefix.isEmpty());
    m_computer->setText(drive.computerName.isEmpty() ? say("This computer") : drive.computerName);
    m_encryption->setText(drive.encrypted ? say("On. Files are encrypted on this computer before they are sent.") : say("Off. Files are sent as they are."));
}

QString DrivesTab::connectionSentence(const std::optional<ConnectionInfo> &last)
{
    if (!last) return say("Not connected yet");
    const ConnectionSummary s = summarize(*last);
    if (!s.encrypted) return say("Not encrypted in transit");
    const QString version = QString::fromStdString(s.tlsVersion);
    if (s.quantumProtected)
        return version.isEmpty() ? say("Encrypted in transit, with protection against future quantum computers")
                                 : say("Encrypted in transit (TLS %1), with protection against future quantum computers").arg(version);
    return version.isEmpty() ? say("Encrypted in transit") : say("Encrypted in transit (TLS %1)").arg(version);
}

void DrivesTab::setConnection(const std::optional<ConnectionInfo> &last)
{
    m_connection->setText(connectionSentence(last));
}

void DrivesTab::askToDisconnect()
{
    if (m_question) return;
    auto *box = new QMessageBox(QMessageBox::Warning, say("Disconnect This Computer"),
                                say("Stop syncing the %1 drive on this computer? The files stay in this folder and in your drive.").arg(m_name),
                                QMessageBox::NoButton, this);
    m_question = box;
    box->setObjectName(QStringLiteral("disconnectQuestion"));
    box->setTextFormat(Qt::PlainText);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setWindowModality(Qt::WindowModal);
    QPushButton *cancel = box->addButton(say("Cancel"), QMessageBox::ActionRole);   // (both are actions, so they stay in the order of the design: Cancel, then Disconnect)
    QPushButton *go = box->addButton(say("Disconnect"), QMessageBox::ActionRole);
    cancel->setObjectName(QStringLiteral("disconnectCancel"));
    go->setObjectName(QStringLiteral("disconnectConfirm"));
    box->setDefaultButton(cancel);
    box->setEscapeButton(cancel);
    connect(go, &QPushButton::clicked, this, [this] {
        setDisconnecting(true);
        Q_EMIT disconnectConfirmed();
    });
    box->open();
}

void DrivesTab::setDisconnecting(bool on)
{
    m_disconnect->setEnabled(!on);
    m_open->setEnabled(!on);
    m_waiting->setText(on ? say("Disconnecting…") : QString());
    m_waiting->setVisible(on);
    if (on) m_problem->hide();
}

void DrivesTab::showDisconnectProblem(const QString &problem)
{
    setDisconnecting(false);
    m_problem->setText(problem);
    m_problem->setVisible(!problem.isEmpty());
}

QString DrivesTab::retentionText(quint64 days)
{
    if (days == kForeverDays) return say("Forever");
    if (days == 365) return say("1 year");
    return say("%1 days").arg(days);
}

QString DrivesTab::dayText(const QDateTime &when)
{
    return QLocale().toString(when.date(), QStringLiteral("MMMM d, yyyy"));
}

void DrivesTab::setRetention(const RetentionView &view)
{
    m_view = view;
    m_retentionBusy = false;
    m_retentionProblem->hide();
    showRetentionRow();
}

// Shows m_view: the choice in force, and while a shorter one waits, the day it takes effect and Undo.
void DrivesTab::showRetentionRow()
{
    m_applyingRetention = true;
    m_retention->setEnabled(m_view.known && !m_retentionBusy);
    if (!m_view.known) {
        m_retention->setCurrentIndex(-1);
    } else {
        int at = m_retention->findData(QVariant::fromValue(m_view.chosenDays));
        if (at < 0) {   // (a value no choice offers, set by a newer program: shown as it is)
            m_retention->addItem(retentionText(m_view.chosenDays), QVariant::fromValue(m_view.chosenDays));
            at = m_retention->count() - 1;
        }
        m_retention->setCurrentIndex(at);
    }
    m_applyingRetention = false;
    const bool unreadable = m_view.known && m_view.unreadable > 0;   // (everything is kept meanwhile; a change is still possible)
    const bool waiting = m_view.known && !unreadable && m_view.pending && m_view.takesEffect.isValid();
    QString note;
    if (unreadable) note = say("One computer's setting could not be read. Old versions are kept until it can.");
    else if (waiting) note = say("Takes effect on %1. Until then everything is still kept.").arg(dayText(m_view.takesEffect));
    m_retentionNote->setText(note);
    m_retentionNote->setVisible(!note.isEmpty());
    m_retentionUndo->setVisible(waiting && m_view.canUndo);
    m_retentionUndo->setEnabled(!m_retentionBusy);
}

QString DrivesTab::waitingText(int why)
{
    switch (static_cast<Why>(why)) {
    case Why::NotStamped: return say("Cleanup is waiting until every computer has opened the drive with this version of JeffDrive.");
    case Why::TimeMissing:
    case Why::TimeFarFromLocal:
    case Why::TimeBeforeModified:
    case Why::TimeBeforeIntent: return say("Cleanup is waiting because the clock of your storage service and this computer's clock do not agree.");
    case Why::StampAhead: return say("Cleanup is waiting because your storage service's list of files looks out of date. Check again in a few minutes.");
    case Why::PolicyUnreadable:
    case Why::GcUnreadable:
    case Why::HoldUnreadable:
    case Why::HoldNamesUnread:
    case Why::Unreadable: return say("Cleanup is waiting because something on your drive could not be read.");
    case Why::RetiredIsActive: return say("Cleanup is waiting because a computer marked as gone has written to the drive again.");
    case Why::OverTheCap: return say("Cleanup is waiting: more could be freed at once than one cleanup removes.");
    default: return QString();   // (not turned on yet: nothing to add)
    }
}

// Shows what the check found, and what this computer's last cleanup did.
void DrivesTab::setCleanup(const CleanupView &view)
{
    m_cleanup = view;
    m_cleanupBusy = false;
    m_cleanupCheck->setEnabled(true);
    m_cleanupRetire->setEnabled(true);
    if (!view.known) {
        m_cleanupNote->hide();
        m_cleanupPaused->hide();
        m_cleanupRetire->hide();
        return;
    }
    QStringList lines;
    // The bucket's list check was run and the service lagged: cleanup stays off, and the figures do not promise anything.
    if (view.listAnswered && !view.listProven) lines << say("Cleanup is off: this storage service does not show new items in its list right away.");
    if (view.figuresKnown) {
        const QString freed = QLocale().formattedDataSize(qint64(view.freeableBytes), 1);
        const QString held = QLocale().formattedDataSize(qint64(view.heldBytes), 1);
        // Until the bucket has passed the list check nothing can be freed at all, so the figure does not say it can.
        if (view.listProven)
            lines << say("Can be freed now: %1. Held by pieces still in use: %2.").arg(freed, held);
        else if (!view.listAnswered)
            lines << say("Could be freed once this bucket passes the list check: %1. Held by pieces still in use: %2.").arg(freed, held);
        if (view.lastRun.isValid() && view.lastOutcome != CleanupView::LastRun::None) {
            const QString day = dayText(view.lastRun);
            using LR = CleanupView::LastRun;
            if (view.lastOutcome == LR::PolicyWait)
                lines << say("Last cleanup on this computer: %1. It is waiting: the setting was changed less than a day ago.").arg(day);
            else if (view.lastOutcome == LR::Waiting)
                lines << say("Last cleanup on this computer: %1. It is waiting for the safety days to pass.").arg(day);
            else if (view.lastOutcome == LR::Refused)
                lines << (view.lastReason.isEmpty() ? say("Last cleanup on this computer: %1. It did not go on, because something on your drive needs attention.").arg(day)
                                                    : say("Last cleanup on this computer: %1. It did not go on. %2").arg(day, view.lastReason));
            else if (view.lastOutcome == LR::Failed)
                lines << say("Last cleanup on this computer: %1. It could not finish and will try again.").arg(day);
            else
                lines << say("Last cleanup on this computer: %1. Moved %2 stored items to the trash on your drive and removed %3 from it for good.")
                             .arg(day).arg(view.lastMoved).arg(view.lastEmptied);
            if (view.lastRestored > 0) lines << say("Put back from the trash because they were needed again: %1.").arg(view.lastRestored);
            if (view.lastUnchanged && view.lastChecked.isValid())
                lines << say("Checked on %1: nothing has changed since then.").arg(dayText(view.lastChecked));
        } else {
            lines << say("This computer has not run a cleanup yet.");
        }
    }
    QString about;   // the sentence about one computer (or the drive's list), with its way out
    if (view.refused) {
        const QString who = view.computer.isEmpty() ? say("A computer") : view.computer;
        const Why why = static_cast<Why>(view.why);
        if (view.aboutThisComputer && (view.paused || why == Why::NotStamped))
            about = say("Cleanup is paused: this computer's own records on your drive cannot be used. Disconnect this computer below and connect it again; it joins as a new computer, and the old entry can then be marked as gone.");
        else if (why == Why::UnknownKey)
            about = say("Cleanup is paused: %1's records use a key this computer does not have yet. Update JeffDrive on this computer and check again.").arg(who);
        else if (why == Why::NotStamped)
            about = say("Cleanup is waiting: %1 has not opened the drive with a JeffDrive that knows about cleanup.").arg(who);
        else if (why == Why::RosterDamaged)
            about = view.reason;
        else if (view.paused)
            about = view.since.isValid() ? say("Cleanup is paused: %1's records cannot be read since %2.").arg(who, dayText(view.since))
                                         : say("Cleanup is paused: %1's records cannot be read.").arg(who);
        else {
            const QString w = waitingText(view.why);
            if (!w.isEmpty()) lines << w;
        }
    }
    m_cleanupNote->setText(lines.join(QLatin1Char(' ')));
    m_cleanupNote->setVisible(!lines.isEmpty());
    m_cleanupPaused->setText(about);
    m_cleanupPaused->setVisible(!about.isEmpty());
    m_cleanupRetire->setVisible(view.refused && view.canRetire && !view.aboutThisComputer && !view.device.isEmpty());
}

void DrivesTab::askToRetire()
{
    if (m_retireQuestion || m_cleanupBusy) return;
    const QString who = m_cleanup.computer.isEmpty() ? say("this computer") : m_cleanup.computer;
    auto *box = new QMessageBox(QMessageBox::Question, say("This Computer Is Gone for Good"),
                                say("Mark %1 as gone for good? Cleanup will stop waiting for it. Anything it had not finished saving to your drive is not protected. This cannot be undone.").arg(who),
                                QMessageBox::NoButton, this);
    m_retireQuestion = box;
    box->setObjectName(QStringLiteral("retireQuestion"));
    box->setTextFormat(Qt::PlainText);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setWindowModality(Qt::WindowModal);
    QPushButton *cancel = box->addButton(say("Cancel"), QMessageBox::ActionRole);   // (Cancel, then the action)
    QPushButton *go = box->addButton(say("Mark as Gone"), QMessageBox::ActionRole);
    cancel->setObjectName(QStringLiteral("retireCancel"));
    go->setObjectName(QStringLiteral("retireConfirm"));
    box->setDefaultButton(cancel);
    box->setEscapeButton(cancel);
    const QByteArray device = m_cleanup.device;
    connect(go, &QPushButton::clicked, this, [this, device] {
        if (m_cleanupBusy) return;
        m_cleanupBusy = true;
        m_cleanupRetire->setEnabled(false);
        m_cleanupCheck->setEnabled(false);
        Q_EMIT retireRequested(device);
    });
    box->open();
}

void DrivesTab::showRetentionProblem(const QString &problem)
{
    if (m_cleanupBusy) {   // (the failure may be that of a check or a retire: the buttons work again)
        m_cleanupBusy = false;
        m_cleanupCheck->setEnabled(true);
        m_cleanupRetire->setEnabled(true);
        if (m_cleanup.known) setCleanup(m_cleanup);
        else m_cleanupNote->hide();
    }
    m_retentionBusy = false;
    showRetentionRow();   // (a choice that was not saved is put back)
    m_retentionProblem->setText(problem);
    m_retentionProblem->setVisible(!problem.isEmpty());
}

void DrivesTab::retentionPicked()
{
    if (m_applyingRetention || !m_view.known) return;
    const quint64 days = m_retention->currentData().toULongLong();
    if (days == m_view.chosenDays) return;
    if (days > m_view.chosenDays) {   // longer: at once
        sendChoice(days);
        return;
    }
    askToShorten(days);
}

// The choice goes out with what the row showed, and the row waits for the answer.
void DrivesTab::sendChoice(quint64 days)
{
    if (m_retentionBusy) return;
    m_retentionProblem->hide();
    m_retentionBusy = true;
    const quint64 seen = m_view.chosenDays;
    showRetentionRow();
    Q_EMIT retentionChosen(days, seen);
}

void DrivesTab::askToShorten(quint64 days)
{
    if (m_retentionQuestion) return;
    // The day is counted from the drive's own time (the one the row's "Takes effect" later uses), not from this computer's clock.
    const QDateTime now = m_view.now.isValid() ? m_view.now : QDateTime::currentDateTime();
    auto *box = new QMessageBox(QMessageBox::Question, say("Keep Old Versions for a Shorter Time"),
                                say("Keep old versions and deleted files for %1? Older ones may be removed from your drive. Takes effect on %2. Until then everything is still kept, and you can undo this.")
                                    .arg(retentionText(days), dayText(now.addDays(7))),
                                QMessageBox::NoButton, this);
    m_retentionQuestion = box;
    box->setObjectName(QStringLiteral("retentionQuestion"));
    box->setTextFormat(Qt::PlainText);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setWindowModality(Qt::WindowModal);
    QPushButton *cancel = box->addButton(say("Cancel"), QMessageBox::ActionRole);   // (both are actions, so they stay in the order of the design: Cancel, then Change)
    QPushButton *go = box->addButton(say("Change"), QMessageBox::ActionRole);
    cancel->setObjectName(QStringLiteral("retentionCancel"));
    go->setObjectName(QStringLiteral("retentionChange"));
    box->setDefaultButton(cancel);
    box->setEscapeButton(cancel);
    connect(go, &QPushButton::clicked, this, [this, days] { sendChoice(days); });
    // Whatever closes it, the row shows what is in force until the answer of the drive comes.
    connect(box, &QObject::destroyed, this, [this] { QMetaObject::invokeMethod(this, [this] { if (!m_retentionQuestion) showRetentionRow(); }, Qt::QueuedConnection); });
    box->open();
}

void DrivesTab::recolor()
{
    const QColor red = jp::uiDanger();
    m_disconnect->setStyleSheet(QStringLiteral("QPushButton#disconnectButton { color: %1; border: 1px solid %1; border-radius: 6px; padding: 6px 14px; background: transparent; }"
                                               "QPushButton#disconnectButton:hover, QPushButton#disconnectButton:focus { background: rgba(%2, %3, %4, 28); }"
                                               "QPushButton#disconnectButton:disabled { color: %5; border-color: %5; }")
                                    .arg(red.name()).arg(red.red()).arg(red.green()).arg(red.blue()).arg(jp::uiMuted().name()));
    setColor(m_retentionProblem, red);
    setColor(m_retentionNote, jp::uiMuted());
    setColor(m_problem, red);
    setColor(m_waiting, jp::uiMuted());
}

void DrivesTab::showEvent(QShowEvent *e)
{
    QWidget::showEvent(e);
    recolor();
    Q_EMIT retentionRefreshRequested();
}

void DrivesTab::changeEvent(QEvent *e)
{
    QWidget::changeEvent(e);
    if (e->type() == QEvent::ApplicationPaletteChange || e->type() == QEvent::PaletteChange) {
        if (m_recoloring) return;
        m_recoloring = true;
        recolor();
        m_recoloring = false;
    }
}

} // namespace jd
