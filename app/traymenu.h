#pragma once
// The menu of the tray icon, built from what JeffDrive is doing. It asks for
// nothing itself: each command is a signal, so the menu can be built and
// tested with no tray at all.

#include "synccontroller.h"

#include <QMenu>
#include <QObject>
#include <memory>

namespace jd {

class TrayMenu : public QObject {
    Q_OBJECT
public:
    explicit TrayMenu(SyncController *controller, QObject *parent = nullptr);
    // The menu, remade whenever the status or the recent list changes. The
    // caller shows it (QSystemTrayIcon::setContextMenu); this class owns it.
    QMenu *menu() const { return m_menu.get(); }

Q_SIGNALS:
    void openFolderRequested();
    void openWindowRequested();
    void shareFileRequested();    // "Share a File…" (offered while a drive is set up)
    void showStatusRequested();   // the problem line
    void showSettingsRequested();
    void setUpRequested();         // "Set Up JeffDrive..." (offered while there is no drive)
    void retryRequested();        // "Try Again" after the drive could not start
    void showInFolderRequested(const QString &path);
    void quitRequested();

private:
    void rebuild();
    SyncController *m_controller;
    std::unique_ptr<QMenu> m_menu;
};

} // namespace jd
