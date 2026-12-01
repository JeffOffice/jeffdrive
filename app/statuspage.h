#pragma once
// The Status page of the main window: the status line with its mark, and the
// two buttons. It follows the controller while it is on screen.

#include "statusmodel.h"
#include "synccontroller.h"

#include <QWidget>

class QEvent;
class QLabel;
class QProgressBar;
class QPushButton;
class QTimer;
class QVBoxLayout;

namespace jd {

class StatusPage : public QWidget {
    Q_OBJECT
public:
    explicit StatusPage(SyncController *controller, QWidget *parent = nullptr);

    // How many times the page's contents were changed (a status that says the same changes nothing: see StatusModel).
    int updateCount() const { return m_updates; }
    // Asks the model again (the time has moved on): called by the page's own timer, and by tests.
    void tick();

Q_SIGNALS:
    void openFolderRequested();
    // A file's folder (the path of a file in the drive, as this computer has it).
    void showInFolderRequested(const QString &path);
    void retryRequested();
    void setUpRequested();
    void reenterKeysRequested();

protected:
    void changeEvent(QEvent *e) override;

private:
    void refresh();
    void applyColors();
    void buildPauseButton(bool isResume);
    void buildProblems();
    void buildRecent();
    void act(RowAction action, const ProblemRow &row);
    SyncController *m_controller;
    int m_updates = 0;
    StatusView m_view;
    bool m_haveView = false, m_applying = false;
    QLabel *m_mark, *m_line, *m_detail, *m_extra, *m_activity, *m_amount, *m_current, *m_folderValue, *m_filesValue, *m_driveHeading, *m_recentHeading;
    QWidget *m_progressBox, *m_driveCard, *m_recentCard;
    QProgressBar *m_bar;
    QVBoxLayout *m_problems, *m_recentList;
    QTimer *m_timer;
    QList<QLabel *> m_muted;
    QPushButton *m_folder, *m_pause, *m_setup, *m_retry, *m_reenter;
};

// A page that has only its title (the pages that come in later steps).
QWidget *titlePage(const QString &title, QWidget *parent = nullptr);

} // namespace jd
