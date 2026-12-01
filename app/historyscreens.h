#pragma once
// The three history screens of the main window: Version History (one file), Deleted Files, and Restore to a Day. They show what
// HistoryModel says and call it; they hold no engine state. Every text that comes from the drive (a file's name, a computer's name)
// is shown as plain text.

#include "historymodel.h"

#include <QDate>
#include <QPointer>
#include <QWidget>
#include <functional>

class QDateEdit;
class QHBoxLayout;
class QLabel;
class QLineEdit;
class QMessageBox;
class QProgressBar;
class QPushButton;
class QStackedWidget;
class QTableView;
class QVBoxLayout;

namespace jd {

class Card;
class RowsModel;

// Progress of the restore a page started, and how it ended: the file it is on, Cancel while it runs, the model's sentences after.
class RestoreStatus : public QWidget {
    Q_OBJECT
public:
    explicit RestoreStatus(QWidget *parent = nullptr);
    void setModel(HistoryModel *model);
    // The page's restore was accepted: shows it running (or, when the model is already restoring, that one is).
    void begin();
    void clear();
    bool running() const { return m_running; }
    bool finished() const { return m_finished; }

Q_SIGNALS:
    void dismissed();
    void restoreEnded(const jd::RestoreReport &report);

private:
    void onProgress(const RestoreProgress &p);
    void onFinished(const RestoreReport &r);
    QPointer<HistoryModel> m_model;
    Card *m_card;
    QLabel *m_headline, *m_current;
    QProgressBar *m_bar;
    QVBoxLayout *m_details;
    QPushButton *m_cancel, *m_done;
    bool m_running = false, m_finished = false;
};

// What the three pages share: a title, the problem sentence, the out-of-date notice with Refresh, and the restore status.
class HistoryPage : public QWidget {
    Q_OBJECT
public:
    void setModel(HistoryModel *model);
    HistoryModel *model() const { return m_model; }
    QString problemText() const;
    bool outOfDateShown() const;
    RestoreStatus *restoreStatus() const { return m_status; }

protected:
    HistoryPage(const QString &title, QWidget *parent);
    QVBoxLayout *content() const { return m_content; }
    virtual void attached() {}      // the model was set (null: taken away)
    virtual void reload() = 0;      // Refresh: asks again
    virtual void updateEnabled() = 0;   // busy, loading, or the selection changed
    bool busy() const { return !m_model || m_model->restoring() || m_model->previewing(); }
    void showProblem(const QString &sentence);
    // Shows the restore as running, or the reason it was refused.
    void started(const Started &s);
    void changeEvent(QEvent *e) override;
    // A muted label (colors follow the theme).
    void addMuted(QLabel *l);

private:
    void syncProblem();
    void syncOutOfDate();
    QPointer<HistoryModel> m_model;
    QLabel *m_problem = nullptr, *m_outOfDate = nullptr;
    QWidget *m_outOfDateBar;
    QPushButton *m_refresh;
    QVBoxLayout *m_content;
    RestoreStatus *m_status;
    QString m_shown;
    QList<QLabel *> m_muted;
    bool m_applying = false;
};

class VersionHistoryPage : public HistoryPage {
    Q_OBJECT
public:
    explicit VersionHistoryPage(QWidget *parent = nullptr);
    // The folder the drive is kept in on this computer: files are chosen inside it.
    void setDriveFolder(const QString &folder) { m_folder = folder; }
    // Opens the list for a file (a path relative to the drive's folder).
    void showFile(const QString &relativePath);
    // A path on this computer: opened when it is inside the drive's folder, and says so when it is not.
    void showLocalFile(const QString &path);
    QString file() const { return m_file; }
    // Test hook: how the "Save a Copy As…" name is chosen (null: a file dialog).
    std::function<QString(const QString &suggested)> chooseCopyName;
    std::function<QString()> chooseFile;

protected:
    void attached() override;
    void reload() override;
    void updateEnabled() override;

private:
    void saveCopy();
    void pickFile();
    int selectedRow() const;
    QString m_folder, m_file;
    QLabel *m_name, *m_hint;
    QPushButton *m_choose, *m_more, *m_restore, *m_save;
    QTableView *m_table;
    RowsModel *m_rows;
};

class DeletedFilesPage : public HistoryPage {
    Q_OBJECT
public:
    explicit DeletedFilesPage(QWidget *parent = nullptr);
    void showFolder(const QString &folder);

protected:
    void attached() override;
    void reload() override;
    void updateEnabled() override;

private:
    int selectedRow() const;
    void loadMoreIfAtEnd();
    void askRestoreAll();
    QLineEdit *m_folder;
    QString m_listed;   // the folder the list was last read for
    QPointer<QMessageBox> m_confirm;
    QLabel *m_hint;
    QPushButton *m_more, *m_restore, *m_restoreFolder;
    QTableView *m_table;
    RowsModel *m_rows;
};

class RestoreDayPage : public HistoryPage {
    Q_OBJECT
public:
    explicit RestoreDayPage(QWidget *parent = nullptr);
    // The day the picker offers first and the last it allows (tests fix it; null: the computer's date).
    void setToday(const QDate &today);
    // The confirmation for a plan: the explanation lines in order, with the emphasized one in bold. (The model's previewReady does this; a test can too.)
    void showPreview(const DayPreview &preview);
    enum class Step { Pick, Waiting, Confirm, Restoring, Finished };
    Step step() const;

protected:
    void attached() override;
    void reload() override;
    void updateEnabled() override;

private:
    void startPreview();
    void backToPick();
    void restore();
    QStackedWidget *m_steps;
    QDateEdit *m_day;
    QPushButton *m_preview = nullptr, *m_cancelPreview = nullptr, *m_close = nullptr, *m_restore = nullptr, *m_cancel = nullptr;
    QVBoxLayout *m_lines;
    QHBoxLayout *m_confirmButtons;
    DayPreview m_plan;
    QDate m_today;
};

} // namespace jd
