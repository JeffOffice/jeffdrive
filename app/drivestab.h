#pragma once
// The Drives tab of the Settings page: what this computer knows about its drive (the folder, the storage service, the bucket, this
// computer's name, whether the files are encrypted) and the one button that cannot be taken back, Disconnect This Computer. Every text
// here is plain text; no secret is ever shown, because none is passed in.

#include "connection.h"
#include "driveconfig.h"
#include "retentionmodel.h"

#include <functional>
#include <optional>

#include <QPointer>
#include <QWidget>

class QComboBox;
class QLabel;
class QMessageBox;
class QPushButton;

namespace jd {

class ElidedLabel;

class DrivesTab : public QWidget {
    Q_OBJECT
public:
    explicit DrivesTab(const DriveConfig &drive, QWidget *parent = nullptr);

    // Shows what the settings say now. Does not end a disconnect that is under way.
    void setDrive(const DriveConfig &drive);
    // How the last connection to the storage service is protected, in plain words; nothing yet reads "Not connected yet".
    void setConnection(const std::optional<ConnectionInfo> &last);
    static QString connectionSentence(const std::optional<ConnectionInfo> &last);
    // What the drive is called in a sentence: the folder's own name.
    static QString driveName(const DriveConfig &drive);
    // Asks first: opens the question (Cancel is the default button). Disconnect makes disconnectConfirmed(), Cancel and closing do nothing.
    void askToDisconnect();
    // The disconnect is under way (the button waits), or it did not happen (`problem` says why, and the button works again).
    void setDisconnecting(bool on);
    void showDisconnectProblem(const QString &problem);

    // The retention row: what the drive keeps by now. Until this is called (or when the view is not known) the choice is shown but cannot be made.
    void setRetention(const RetentionView &view);
    void showRetentionProblem(const QString &problem);
    static QString retentionText(quint64 days);   // "7 days", "30 days", "1 year", "Forever"
    // A shorter choice asks first (Cancel, then Change). `days` is one of the four choices.
    void askToShorten(quint64 days);
    // What cleanup would do, asked for with the button under the setting: "Can be freed now", "Held by pieces still in use", or the pause
    // of a drive with a computer whose records cannot be read (with "This computer is gone for good", which asks first: Cancel, then Mark).
    // Nothing here removes anything; the line says so.
    void setCleanup(const CleanupView &view);
    void askToRetire();
    static QString waitingText(int why);

Q_SIGNALS:
    void openFolderRequested();
    void disconnectConfirmed();
    void retentionChosen(quint64 days, quint64 seenDays);   // a longer choice at once, a shorter one after its question; `seenDays`: what the row showed when it was made
    void retentionUndoRequested(const QByteArray &newestDevice, quint64 newestNumber);   // names the newest setting the row saw
    void retentionRefreshRequested();     // the tab is shown: the answer is wanted
    void cleanupCheckRequested();         // "Check What Could Be Freed": reads the whole drive
    void retireRequested(const QByteArray &device);   // "This computer is gone for good", confirmed

protected:
    void changeEvent(QEvent *e) override;
    void showEvent(QShowEvent *e) override;

private:
    void recolor();
    void retentionPicked();
    void sendChoice(quint64 days);
    void showRetentionRow();
    static QString dayText(const QDateTime &when);
    ElidedLabel *m_folder = nullptr;
    QLabel *m_service = nullptr, *m_bucket = nullptr, *m_prefix = nullptr, *m_prefixLabel = nullptr, *m_computer = nullptr, *m_encryption = nullptr, *m_connection = nullptr;
    QLabel *m_problem = nullptr, *m_heading = nullptr, *m_waiting = nullptr;
    QPushButton *m_open = nullptr, *m_disconnect = nullptr;
    QPointer<QMessageBox> m_question, m_retentionQuestion;
    QComboBox *m_retention = nullptr;
    QLabel *m_retentionNote = nullptr, *m_retentionProblem = nullptr, *m_retentionLabel = nullptr;
    QPushButton *m_retentionUndo = nullptr;
    QPushButton *m_cleanupCheck = nullptr, *m_cleanupRetire = nullptr;
    QLabel *m_cleanupNote = nullptr, *m_cleanupPaused = nullptr;
    CleanupView m_cleanup;
    QPointer<QMessageBox> m_retireQuestion;
    bool m_cleanupBusy = false;   // a check or a retire is under way
    RetentionView m_view;
    bool m_applyingRetention = false;
    bool m_retentionBusy = false;   // a change or Undo is under way: the combo and Undo wait for its answer
    QString m_name;
    bool m_recoloring = false;
};

} // namespace jd
