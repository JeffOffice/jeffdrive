#pragma once
// The main window: the JeffOffice File screen (sidebar and page) with
// JeffDrive's pages. Closing it hides it, because the program lives in the
// tray; with no tray there is nowhere to hide to, so it is minimized and
// Quit is in the sidebar.

#include "synccontroller.h"

#include <QWidget>

class QLabel;

namespace jp { class FileScreen; }

namespace jd {

class MainWindow : public QWidget {
    Q_OBJECT
public:
    // `hasTray`: the desktop has a system tray the program can hide into.
    MainWindow(SyncController *controller, bool hasTray, QWidget *parent = nullptr);

    jp::FileScreen *screen() const { return m_screen; }
    // Raises the window above the others and shows its Status page.
    void bringForward();
    void showPage(const QString &key);
    // From now on closing really closes: the program is quitting.
    void allowClose() { m_quitting = true; }

Q_SIGNALS:
    void quitRequested();
    void openFolderRequested();
    void showInFolderRequested(const QString &path);
    void retryRequested();
    void setUpRequested();
    void reenterKeysRequested();

protected:
    void closeEvent(QCloseEvent *event) override;
    void changeEvent(QEvent *event) override;

private:
    SyncController *m_controller;
    bool m_hasTray;
    bool m_quitting = false;
    jp::FileScreen *m_screen;
    QLabel *m_badge = nullptr;
};

} // namespace jd
