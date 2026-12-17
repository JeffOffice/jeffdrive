#pragma once
// The Settings page of the main window: a bar of tabs, and on each tab what the person can change. A change is made at once (through
// AppSettings, which saves it and applies it); there is no Save button. Only tabs that have something on them are in the bar: a later
// tab joins it with addTab().

#include "connection.h"
#include "driveconfig.h"

#include <QList>
#include <functional>
#include <memory>
#include <optional>
#include <QPointer>
#include <QString>
#include <QWidget>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QMessageBox;
class QPushButton;
class QSpinBox;
class QTabWidget;

namespace jd {

class AppSettings;
class Autostart;
class DrivesTab;
class RetentionModel;

class SettingsPage : public QWidget {
    Q_OBJECT
public:
    // Neither is owned; both must outlive the page. `autostart` null: the choice to start at sign-in is not shown.
    SettingsPage(AppSettings *settings, Autostart *autostart, QWidget *parent = nullptr);

    // Adds a tab after the others and takes its content. `key` is for the code ("general"), `title` is what the bar says.
    void addTab(const QString &key, const QString &title, QWidget *content);
    QStringList tabKeys() const;
    QStringList tabTitles() const;
    QString currentTab() const;
    void showTab(const QString &key);
    // Shows what the settings and the disk say now (the page does this each time it is shown).
    void refresh();
    // Where the page asks which drive this computer has (the settings only, never a secret). Nothing, or no drive: no Drives tab.
    // The last connection of the drive, for the Drives tab (null: none yet).
    void setConnectionSource(std::function<std::optional<ConnectionInfo>()> source);
    // The same, from a record that may change while the page is shown: the row follows it (the news may come from any thread).
    void setConnectionRecord(std::shared_ptr<ConnectionRecord> record);
    ~SettingsPage() override;
    void setDriveSource(std::function<std::optional<DriveConfig>()> source);
    // The disconnect did not happen: the Drives tab says why and its button works again.
    void showDisconnectProblem(const QString &problem);
    // Where the Drives tab's "keep old versions for" row gets and saves its answer (not owned; null: the row is shown but cannot be changed).
    void setRetentionModel(RetentionModel *model);

Q_SIGNALS:
    void openFolderRequested();
    void disconnectRequested();

protected:
    void showEvent(QShowEvent *e) override;
    void changeEvent(QEvent *e) override;

private:
    struct LimitRow {
        QComboBox *mode = nullptr;
        QSpinBox *value = nullptr;
        QComboBox *unit = nullptr;
    };
    QWidget *buildGeneral();
    QWidget *buildSyncing();
    QWidget *buildLeaveOut();
    void showLeaveOut();
    void addLeaveOut();
    void askRestoreLeaveOutDefaults();
    LimitRow buildLimitRow(QWidget *parent, const char *prefix, const QString &name);
    QWidget *card(QWidget *parent);
    QLabel *note(const QString &text, QWidget *parent, const char *name, bool danger = false);
    void showLimit(const LimitRow &row, quint64 bytes);
    void applyLimit(bool upload);
    void showProxy();
    void applyProxy();
    void applyPassword();
    void syncAutostart();
    void recolor();
    void updateDrives();
    void wireRetention();
    void removeTab(const QString &key);

    AppSettings *m_settings;
    Autostart *m_autostart;
    QTabWidget *m_tabs;
    QStringList m_keys;
    QCheckBox *m_autostartBox = nullptr, *m_noticeBox = nullptr, *m_processorBox = nullptr;
    QComboBox *m_theme = nullptr, *m_proxyMode = nullptr;
    LimitRow m_up, m_down;
    QLabel *m_autostartProblem = nullptr, *m_speedProblem = nullptr, *m_proxyProblem = nullptr;
    QWidget *m_proxyFields = nullptr;
    std::function<std::optional<DriveConfig>()> m_driveSource;
    std::function<std::optional<ConnectionInfo>()> m_connectionSource;
    std::shared_ptr<ConnectionRecord> m_record;
    QPointer<DrivesTab> m_drives;
    QPointer<RetentionModel> m_retention;
    QLineEdit *m_host = nullptr, *m_port = nullptr, *m_user = nullptr, *m_password = nullptr;
    QListWidget *m_leaveList = nullptr;
    QLineEdit *m_leaveField = nullptr;
    QPushButton *m_leaveAdd = nullptr, *m_leaveRemove = nullptr, *m_leaveDefaults = nullptr;
    QLabel *m_leaveProblem = nullptr;
    QPointer<QMessageBox> m_leaveConfirm;
    QList<QLabel *> m_muted, m_danger;
    bool m_applying = false, m_recoloring = false;
    bool m_passwordEdited = false;
};

} // namespace jd
