#pragma once
// The Status page of the main window: the status line with its mark, and the
// two buttons. It follows the controller while it is on screen.

#include "statusmodel.h"
#include "synccontroller.h"

#include <QStringList>
#include <QWidget>
#include <vector>

class QEvent;
class QHideEvent;
class QShowEvent;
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
    // The person asked for the version history of a file (its path as this computer has it).
    void versionHistoryRequested(const QString &path);
    void retryRequested();
    void setUpRequested();
    void reenterKeysRequested();
    // Delete All on the empty-folder notice that showed this many files.
    void deleteAllRequested(qint64 shown);
    // Dismiss on the kept-copies card.
    void dismissKeptCopiesRequested();
    // Choose… on the card for files that wait for the person's choice, and Dismiss on the card for the ones that could not be moved.
    void choiceRequested();
    void dismissChoiceProblemRequested();

protected:
    void changeEvent(QEvent *e) override;
    void showEvent(QShowEvent *e) override;
    void hideEvent(QHideEvent *e) override;
    bool eventFilter(QObject *o, QEvent *e) override;

private:
    void refresh();
    void applyColors();
    void buildPauseButton(bool isResume);
    void syncProblems(bool force);
    void syncRecent(bool force);
    void setRecentStyle();
    void scheduleTick();
    void requestRetry();
    void setRetrying(bool on);
    void applyRetryLook();
    void act(RowAction action, const ProblemRow &row);
    struct ProblemWidgets {
        QWidget *card = nullptr;
        QLabel *sentence = nullptr, *file = nullptr, *advice = nullptr;
        std::vector<QPushButton *> buttons;
    };
    struct RecentWidgets {
        QPushButton *row = nullptr;
        QLabel *name = nullptr, *what = nullptr, *when = nullptr;
    };
    std::vector<ProblemWidgets> m_problemRows;
    std::vector<RecentWidgets> m_recentRows;
    QStringList m_problemKey, m_recentKey;
    qint64 m_nextChangeMs = -1, m_dueMs = 0;
    bool m_retrying = false;
    QTimer *m_retryTimer = nullptr;
    SyncController *m_controller;
    int m_updates = 0;
    StatusView m_view;
    bool m_haveView = false, m_applying = false;
    QLabel *m_mark, *m_line, *m_detail, *m_extra, *m_activity, *m_amount, *m_current, *m_folderValue, *m_filesValue, *m_driveHeading, *m_recentHeading;
    QWidget *m_progressBox = nullptr, *m_driveCard = nullptr, *m_recentCard = nullptr;
    QProgressBar *m_bar;
    QVBoxLayout *m_problems, *m_recentList;
    QTimer *m_timer = nullptr;
    QList<QLabel *> m_muted;
    QPushButton *m_folder, *m_pause, *m_setup, *m_retry, *m_reenter;
};

// A page that has only its title (the pages that come in later steps).
QWidget *titlePage(const QString &title, QWidget *parent = nullptr);

} // namespace jd
