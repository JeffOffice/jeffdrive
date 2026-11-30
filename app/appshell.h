#pragma once
// The running program: the controller, the main window, and the tray icon with
// its menu, wired together.

#include "mainwindow.h"
#include "synccontroller.h"
#include "traymenu.h"

#include <QObject>
#include <QSystemTrayIcon>

namespace jd {

class AppShell : public QObject {
    Q_OBJECT
public:
    // `trayAvailable`: QSystemTrayIcon::isSystemTrayAvailable(), passed in so a
    // test can ask for the other case.
    explicit AppShell(bool trayAvailable, QObject *parent = nullptr);
    ~AppShell() override;

    SyncController *controller() { return &m_controller; }
    MainWindow *window() { return &m_window; }
    TrayMenu *trayMenu() { return &m_menu; }
    QSystemTrayIcon *tray() { return m_tray; }
    // Ends the program (the window would otherwise refuse to close and hold it).
    void quit();

private:
    void updateTray();
    SyncController m_controller;
    MainWindow m_window;
    TrayMenu m_menu;
    QSystemTrayIcon *m_tray = nullptr;
};

} // namespace jd
