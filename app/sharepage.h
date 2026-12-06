#pragma once
// The Share Links page of the main window: share one file of the drive with a link that expires, and see, copy, and stop the links
// made so far. It shows what ShareModel says and calls it; it holds no engine state. A link is kept in memory only while it is shown,
// is never logged, and is never put through the clipboard guard (it is copied to be pasted). Every text that comes from the drive (a
// file's name) is shown as plain text, and every problem is the model's own sentence.

#include "sharemodel.h"

#include <QHash>
#include <QPointer>
#include <QString>
#include <QWidget>
#include <functional>

class QComboBox;
class QKeyEvent;
class QLabel;
class QLineEdit;
class QMessageBox;
class QProgressBar;
class QPushButton;
class QVBoxLayout;

namespace jd {

class Card;
class ElidedLabel;

class SharePage : public QWidget {
    Q_OBJECT
public:
    explicit SharePage(QWidget *parent = nullptr);
    // What the page asks (null: no drive is set up or connected here; the page says so with the model's sentence). Not owned.
    void setModel(ShareModel *model);
    // The folder the drive is kept in on this computer: the file picker opens there.
    void setDriveFolder(const QString &folder);
    // "Share a File": the file picker, then the panel with the lifetime and the warning. Does nothing while no drive is connected or a
    // file is going up.
    void startShare();
    enum class Step { Idle, Create, Sending, Ready };
    Step step() const { return m_step; }
    // Rows are drawn at most this many (the model's own limit is higher); the page then says some are not shown.
    static constexpr int kMaxRows = 200;

    // Test hooks: how the file is chosen (gets the folder to start in; null: a file dialog).
    std::function<QString(const QString &)> chooseFile;

protected:
    void changeEvent(QEvent *e) override;
    void keyPressEvent(QKeyEvent *e) override;

private:
    struct RowWidgets {
        QString key;
        bool expired = false;
        QWidget *widget = nullptr;
        ElidedLabel *name = nullptr;
        QLabel *expires = nullptr;
        QPushButton *copy = nullptr, *stop = nullptr;
    };
    void showStep(Step step);
    void sync();
    void syncRows();
    void syncList();
    void createLink();
    void cancelCreate();
    void askToStop(const QString &key, const QString &name);
    void showReady(const ShareReady &made);
    void copyToClipboard(const QString &link);
    void forgetLink();
    void clearMessages();
    void setProblem(QLabel *l, const ShareProblem &p);
    void addMuted(QLabel *l);
    void addDanger(QLabel *l);
    void recolor();
    void recolorParts();
    QPointer<ShareModel> m_model;
    QString m_driveFolder, m_path, m_link;
    Step m_step = Step::Idle;
    ShareLifetime m_lifetime = ShareLifetime::SevenDays;
    bool m_applying = false, m_built = false;

    QPushButton *m_share, *m_refresh, *m_create, *m_cancelCreate, *m_cancelShare, *m_copyReady, *m_done;
    QLabel *m_intro, *m_notConnected, *m_warning, *m_expiresLabel, *m_lifetimeLabel, *m_createProblem, *m_headline, *m_readyHead, *m_readyExpires,
        *m_copied, *m_note, *m_message, *m_listProblem, *m_empty, *m_loading, *m_listHeading;
    ElidedLabel *m_createName, *m_sendName, *m_readyName;
    QComboBox *m_lifetimeBox;
    QProgressBar *m_bar;
    QLineEdit *m_linkField;
    Card *m_createCard, *m_progressCard, *m_readyCard, *m_rowsCard;
    QVBoxLayout *m_rowsLayout;
    QList<RowWidgets> m_rows;
    QList<QLabel *> m_muted, m_danger;
    QList<QWidget *> m_separators;
    QPointer<QMessageBox> m_question;
};

} // namespace jd
