#pragma once
// The Status page of the main window: the status line with its mark, and the
// two buttons. It follows the controller while it is on screen.

#include "synccontroller.h"

#include <QWidget>

class QLabel;
class QPushButton;

namespace jd {

class StatusPage : public QWidget {
    Q_OBJECT
public:
    explicit StatusPage(SyncController *controller, QWidget *parent = nullptr);

Q_SIGNALS:
    void openFolderRequested();
    void retryRequested();
    void setUpRequested();
    void reenterKeysRequested();

private:
    void refresh();
    SyncController *m_controller;
    QLabel *m_mark, *m_line, *m_detail;
    QPushButton *m_folder, *m_pause, *m_setup, *m_retry, *m_reenter;
};

// A page that has only its title (the pages that come in later steps).
QWidget *titlePage(const QString &title, QWidget *parent = nullptr);

} // namespace jd
