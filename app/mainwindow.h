#pragma once
// The main window: the JeffOffice File screen (sidebar and page) with
// JeffDrive's pages. Closing it hides it, because the program lives in the
// tray; with no tray there is nowhere to hide to, so it is minimized and
// Quit is in the sidebar.

#include "connection.h"
#include "driveconfig.h"
#include "synccontroller.h"

#include <QPointer>
#include <functional>
#include <memory>
#include <optional>
#include <QWidget>

class QAbstractButton;
class QLabel;

namespace jp { class FileScreen; }

namespace jd {

class AppSettings;
class Autostart;
class DeletedFilesPage;
class ExportModel;
class ExportPage;
class HistoryModel;
class RestoreDayPage;
class SettingsPage;
class SharePage;
class ShareFlow;
class RetentionModel;
class ShareModel;
class VersionHistoryPage;

class MainWindow : public QWidget {
    Q_OBJECT
public:
    // `hasTray`: the desktop has a system tray the program can hide into.
    MainWindow(SyncController *controller, bool hasTray, QWidget *parent = nullptr);

    jp::FileScreen *screen() const { return m_screen; }
    // Raises the window above the others and shows its Status page.
    void bringForward();
    void showPage(const QString &key);
    // What the three history pages ask (null: no drive is running here; they say so). Pages already open follow it.
    void setHistoryModel(HistoryModel *model);
    // What the Settings page's "keep old versions for" row asks and saves through (null: the row cannot be changed).
    void setRetentionModel(RetentionModel *model);
    // What the Export page asks (null: no drive is running here; it says so).
    void setExportModel(ExportModel *model);
    // What the Share Links page asks (null: no drive is running here; it says so). Not owned.
    void setShareModel(ShareModel *model);
    // Test hook: how the Share Links page chooses a file (gets the folder to start in; null: a file dialog).
    std::function<QString(const QString &)> shareFileChooser;
    // Opens the Share Links page and starts its file picker (the tray's Share a File).
    void startShare();
    // What the Settings page changes (null: no program settings here; the page is then a plain title). `autostart` null: the choice to
    // start at sign-in is not offered. Neither is owned.
    void setSettings(AppSettings *settings, Autostart *autostart);
    // Where the Settings page asks which drive this computer has (settings only; see SettingsPage::setDriveSource). Null: no Drives tab.
    void setDriveSource(std::function<std::optional<DriveConfig>()> source);
    // Where the Drives tab asks how the drive's last connection is protected (null: none yet).
    void setConnectionSource(std::function<std::optional<ConnectionInfo>()> source);
    // The same, from a record the Drives tab follows while it is shown (null: none yet).
    void setConnectionRecord(std::shared_ptr<ConnectionRecord> record);
    // The Disconnect that was asked for did not happen: the Drives tab says why.
    void showDisconnectProblem(const QString &problem);
    // Opens Version History on a file (its path as this computer has it; one outside the drive's folder is refused with a sentence).
    void showVersionHistory(const QString &path);
    // From now on closing really closes: the program is quitting.
    void allowClose() { m_quitting = true; }

Q_SIGNALS:
    void quitRequested();
    void openFolderRequested();
    void showInFolderRequested(const QString &path);
    void retryRequested();
    void setUpRequested();
    void reenterKeysRequested();
    void deleteAllRequested(qint64 shown);
    void dismissKeptCopiesRequested();
    void choiceRequested();
    void dismissChoiceProblemRequested();
    void disconnectRequested();   // the person confirmed Disconnect This Computer on the Drives tab

protected:
    void closeEvent(QCloseEvent *event) override;
    void changeEvent(QEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;
    void syncSidebarFocus();

private:
    SyncController *m_controller;
    bool m_hasTray;
    bool m_quitting = false;
    jp::FileScreen *m_screen;
    QPointer<HistoryModel> m_history;
    QPointer<RetentionModel> m_retention;
    QPointer<ExportModel> m_export;
    QPointer<ExportPage> m_exportPage;
    ShareFlow *m_flow = nullptr;   // (where the Share Links page is in making a link: it outlives the page, which is made new each time it is shown)
    QPointer<SharePage> m_sharePage;
    std::function<std::optional<DriveConfig>()> m_driveSource;
    std::function<std::optional<ConnectionInfo>()> m_connectionSource;
    std::shared_ptr<ConnectionRecord> m_connectionRecord;
    QPointer<SettingsPage> m_settingsPage;
    AppSettings *m_settings = nullptr;
    Autostart *m_autostart = nullptr;
    QPointer<VersionHistoryPage> m_versionPage;
    QPointer<DeletedFilesPage> m_deletedPage;
    QPointer<RestoreDayPage> m_dayPage;
    QLabel *m_badge = nullptr;
    QList<QAbstractButton *> m_nav;   // the sidebar items that show a page
};

} // namespace jd
