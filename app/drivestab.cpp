#include "drivestab.h"

#include "pagekit.h"
#include "storagepresets.h"

#include "app/icons.h"

#include <QCoreApplication>
#include <QDir>
#include <QEvent>
#include <QFileInfo>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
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

void DrivesTab::recolor()
{
    const QColor red = jp::uiDanger();
    m_disconnect->setStyleSheet(QStringLiteral("QPushButton#disconnectButton { color: %1; border: 1px solid %1; border-radius: 6px; padding: 6px 14px; background: transparent; }"
                                               "QPushButton#disconnectButton:hover, QPushButton#disconnectButton:focus { background: rgba(%2, %3, %4, 28); }"
                                               "QPushButton#disconnectButton:disabled { color: %5; border-color: %5; }")
                                    .arg(red.name()).arg(red.red()).arg(red.green()).arg(red.blue()).arg(jp::uiMuted().name()));
    setColor(m_problem, red);
    setColor(m_waiting, jp::uiMuted());
}

void DrivesTab::showEvent(QShowEvent *e)
{
    QWidget::showEvent(e);
    recolor();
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
