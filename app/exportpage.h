#pragma once
// The Export page of the main window: what to export, where to, Export; then progress; then how it ended, with Open Folder. It shows
// what ExportModel says and calls it; it holds no engine state. Every text that comes from the drive (a file's name) or from the
// person's disk (a path) is shown as plain text.

#include "exportmodel.h"

#include <QDate>
#include <QPointer>
#include <QString>
#include <QWidget>
#include <functional>

class QCheckBox;
class QDateEdit;
class QLabel;
class QPlainTextEdit;
class QPushButton;
class QRadioButton;
class QStackedWidget;
class QProgressBar;

namespace jd {

class Card;
class ElidedLabel;

class ExportPage : public QWidget {
    Q_OBJECT
public:
    explicit ExportPage(QWidget *parent = nullptr);
    void setModel(ExportModel *model);
    // The folder the drive is kept in on this computer: "Only this folder" is chosen inside it.
    void setDriveFolder(const QString &folder);
    // The last day the day box allows is the day before this one (tests fix it; null: the model's).
    void setToday(const QDate &today);
    // How the end of an export is shown (the model's finished() does this; a test can too).
    void showSummary(const ExportSummary &summary);
    enum class Step { Form, Running, Finished };
    Step step() const;
    QString destination() const { return m_destination; }

    // Test hooks: how the folders are chosen (null: a folder dialog), and how a finished export's folder is opened (null: the desktop).
    std::function<QString()> chooseDestination;
    std::function<QString()> chooseOnlyFolder;
    std::function<void(const QString &)> openFolder;

protected:
    void changeEvent(QEvent *e) override;

private:
    void pickDestination();
    void pickOnlyFolder();
    void setDestination(const QString &path);
    void syncForm();
    void syncDayRange();
    void startExport();
    void showRunning();
    void onTotals(quint64 files, quint64 bytes);
    void onProgress(const ExportProgress &p);
    void onRefused(const QString &reason);
    void showForm();
    void addMuted(QLabel *l);
    void addDanger(QLabel *l);
    QPointer<ExportModel> m_model;
    QString m_driveFolder, m_destination, m_only;
    QDate m_today;
    QStackedWidget *m_steps;
    QRadioButton *m_whole, *m_asOf;
    QDateEdit *m_day;
    QCheckBox *m_onlyBox;
    QPushButton *m_onlyChoose, *m_choose, *m_export, *m_cancel, *m_open, *m_done;
    ElidedLabel *m_onlyPath, *m_destPath, *m_current, *m_where;
    QLabel *m_rule, *m_problem, *m_resume, *m_onlyProblem, *m_headline, *m_finishHeadline, *m_written, *m_already, *m_stop, *m_warning, *m_failHead,
        *m_retry;
    QProgressBar *m_bar;
    QPlainTextEdit *m_failures;
    Card *m_finishCard, *m_progressCard;
    QList<QLabel *> m_muted, m_danger;
    bool m_applying = false;
    bool m_built = false;
};

} // namespace jd
