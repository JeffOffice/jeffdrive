#pragma once
// The Drives tab of the Settings page: what this computer knows about its drive (the folder, the storage service, the bucket, this
// computer's name, whether the files are encrypted) and the one button that cannot be taken back, Disconnect This Computer. Every text
// here is plain text; no secret is ever shown, because none is passed in.

#include "connection.h"
#include "driveconfig.h"

#include <optional>

#include <QPointer>
#include <QWidget>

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

Q_SIGNALS:
    void openFolderRequested();
    void disconnectConfirmed();

protected:
    void changeEvent(QEvent *e) override;
    void showEvent(QShowEvent *e) override;

private:
    void recolor();
    ElidedLabel *m_folder = nullptr;
    QLabel *m_service = nullptr, *m_bucket = nullptr, *m_prefix = nullptr, *m_prefixLabel = nullptr, *m_computer = nullptr, *m_encryption = nullptr, *m_connection = nullptr;
    QLabel *m_problem = nullptr, *m_heading = nullptr, *m_waiting = nullptr;
    QPushButton *m_open = nullptr, *m_disconnect = nullptr;
    QPointer<QMessageBox> m_question;
    QString m_name;
    bool m_recoloring = false;
};

} // namespace jd
