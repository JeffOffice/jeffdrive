#pragma once
// The Share Links page of the main window: share one file of the drive with a link that expires, and see, copy, and stop the links
// made so far. It shows what ShareModel says and calls it; it holds no engine state. A link is kept in memory only while it is shown,
// is never logged, and is never put through the clipboard guard (it is copied to be pasted). Every text that comes from the drive (a
// file's name) is shown as plain text, and every problem is the model's own sentence.

#include "sharemodel.h"

#include <QHash>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QWidget>
#include <functional>

class QComboBox;
class QKeyEvent;
class QShowEvent;
class QLabel;
class QLineEdit;
class QMessageBox;
class QProgressBar;
class QPushButton;
class QVBoxLayout;

namespace jd {

class Card;
class ElidedLabel;

enum class ShareStep { Idle, Create, Sending, Ready };

// Where a person is in making a link, kept apart from the page: the File screen builds a new page each time it is shown, and a flow
// that was half done (the file chosen, the file going up, the link ready, a question open) goes on in the new one. It follows the
// model's answers itself, so one that comes while no page is showing is not lost. It belongs to one model: a different model (the drive
// was disconnected, or its keys were typed again) forgets all of it, so a link never outlives its drive. The link is held here only
// while it is shown, and is never logged.
class ShareFlow : public QObject {
    Q_OBJECT
public:
    struct State {
        ShareStep step = ShareStep::Idle;
        QString path;                                          // the file chosen
        ShareLifetime lifetime = ShareModel::defaultLifetime();
        ShareReady ready;                                      // the link, while step is Ready
        bool copied = false;                                   // Copy Link was pressed on the ready link
        ShareProgress progress;
        QString createProblem, listProblem, message;           // sentences ("" for none)
        QString stopKey, stopName;                             // a question about stopping a share that is open
    };
    explicit ShareFlow(QObject *parent = nullptr);
    void setModel(ShareModel *model);   // forgets the flow
    ShareModel *model() const { return m_model; }
    const State &state() const { return m_s; }
    // The page's own steps
    void choose(const QString &path);
    void setLifetime(ShareLifetime l);
    void sendingBegan();
    void cancelCreate();
    void done();
    void noteCopied();
    void setCreateProblem(const QString &sentence);
    void setListProblem(const QString &sentence);
    void setMessage(const QString &text);
    void askToStop(const QString &key, const QString &name);
    void clearStop();

Q_SIGNALS:
    void changed();
    void modelReplaced();

private:
    void reset();
    QPointer<ShareModel> m_model;
    State m_s;
};

class SharePage : public QWidget {
    Q_OBJECT
public:
    explicit SharePage(QWidget *parent = nullptr);
    ~SharePage() override;
    using Step = ShareStep;
    // What the page asks (null: no drive is set up or connected here; the page says so with the model's sentence). Not owned. Sets it on
    // the page's flow.
    void setModel(ShareModel *model);
    // The flow the page shows and changes (null: a flow of the page's own). Not owned; it must outlive the page.
    void setFlow(ShareFlow *flow);
    // The folder the drive is kept in on this computer: the file picker opens there.
    void setDriveFolder(const QString &folder);
    // "Share a File": the file picker, then the panel with the lifetime and the warning. Does nothing while no drive is connected or a
    // file is going up.
    void startShare();
    Step step() const { return m_flow->model() ? m_flow->state().step : Step::Idle; }
    // Rows are drawn at most this many (the model's own limit is higher); the page then says some are not shown.
    static constexpr int kMaxRows = 200;
    static QString pickerTitle();

    // Test hooks: how the file is chosen (gets the folder to start in; null: a file dialog).
    std::function<QString(const QString &)> chooseFile;

protected:
    void changeEvent(QEvent *e) override;
    void keyPressEvent(QKeyEvent *e) override;
    void showEvent(QShowEvent *e) override;

private:
    struct RowWidgets {
        QString key;
        bool expired = false;
        QWidget *widget = nullptr;
        ElidedLabel *name = nullptr;
        QLabel *expires = nullptr;
        QPushButton *copy = nullptr, *stop = nullptr;
    };
    void apply();
    void focusStep(Step step);
    void bindModel();
    void syncRows();
    void syncList();
    void createLink();
    void openQuestion();
    void focusRow(const QString &key, const char *button);
    void copyToClipboard(const QString &link);
    void addMuted(QLabel *l);
    void addDanger(QLabel *l);
    void recolor();
    void recolorParts();
    QPointer<ShareFlow> m_flow, m_ownFlow;
    QPointer<ShareModel> m_bound;
    QString m_driveFolder;
    Step m_shownStep = Step::Idle;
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
