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

void DrivesTab::showRetentionProblem(const QString &problem)
{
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
